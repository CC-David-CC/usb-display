#define _GNU_SOURCE
/* Capture-coherence experiment harness (capture-only: no USB, TCP, tiles,
 * or Android involved).
 *
 * A full-virtual-region override-redirect window is repainted once per
 * "generation" with a single XPutImage (one server request => the window
 * pixmap flips atomically). Per-pixel content encodes (x, y, generation):
 *     R = (x*7  + y*13 + g*29) & 0xff
 *     G = (x*3  + y*11 + g*57) & 0xff
 *     B = (x*5  + y*17 + g*97) & 0xff
 * so any captured frame can be decoded per pixel into the generation it
 * belongs to. A coherent capture contains exactly one generation; mixed
 * generations mean mixed-generation pixels (tearing / stale rectangular
 * regions), which is the defect class under investigation.
 *
 * Capture mechanisms compared (each writes into a caller-owned buffer):
 *   shm_long   persistent MIT-SHM attachment reused (production style)
 *   shm_fresh  new MIT-SHM attachment per capture
 *   xget       XGetImage (server->client copy over the socket)
 *   shm_xsync  MIT-SHM + XSync before reading (sync-call variant)
 *   composite  XComposite-redirected window pixmap (per-window coherence)
 *
 * Conditions: captures taken immediately after a generation is published
 * (racing the compositor) and after settle; optional compositor load from a
 * small excluded-rectangle window.
 *
 * Ownership probe: after a capture, the generation advances with no capture
 * request issued; the held buffer is re-read. Mutation without a request =
 * ownership violation (buffer not immutable during downstream processing).
 *
 * usage:
 *   cap_harness __animate G SETTLE_MS [LOAD_MS]   (internal driver)
 *   cap_harness __load X Y W H MS                 (internal load generator)
 *   cap_harness run MECH [--load 0|1] [--settle MS] [--gens G]
 *                 [--out DIR] [--tag TAG]
 * Prints CSV rows: mech,condition,cap,gen_published,gens_present,mixed,
 * structure,ownership,decode_ms
 * Dumps mixed/stale frames as PPM into --out.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xcomposite.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#define W 3120
#define H 1440
#define VX 3240
#define VY 0
#define CR 29
#define CG 57
#define CB 97

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1) {}
}

static int mod_inv(int c) {
    for (int g = 1; g < 256; g++) if (((c * g) & 0xff) == 1) return g;
    return -1;
}

/* Fill a BGRA frame for generation g. */
static void make_frame(uint32_t *px, int w, int h, int g) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            unsigned br = (unsigned)(x * 7 + y * 13) & 0xff;
            unsigned bg = (unsigned)(x * 3 + y * 11) & 0xff;
            unsigned bb = (unsigned)(x * 5 + y * 17) & 0xff;
            unsigned r = (br + (unsigned)g * CR) & 0xff;
            unsigned gg = (bg + (unsigned)g * CG) & 0xff;
            unsigned b = (bb + (unsigned)g * CB) & 0xff;
            px[y * w + x] = 0xff000000u | (r << 16) | (gg << 8) | b;
        }
    }
}

/* Decode one BGRA pixel at (x,y) into a generation; -1 if inconsistent. */
static int decode_pixel(uint32_t p, int x, int y, int invR, int invG, int invB) {
    unsigned b = p & 0xff;
    unsigned g = (p >> 8) & 0xff;
    unsigned r = (p >> 16) & 0xff;
    unsigned br = (unsigned)(x * 7 + y * 13) & 0xff;
    unsigned bg = (unsigned)(x * 3 + y * 11) & 0xff;
    unsigned bb = (unsigned)(x * 5 + y * 17) & 0xff;
    int gr = (int)(((r - br) & 0xff) * invR) & 0xff;
    int gg = (int)(((g - bg) & 0xff) * invG) & 0xff;
    int gb = (int)(((b - bb) & 0xff) * invB) & 0xff;
    if (gr == gg && gg == gb) return gr;
    return -1;
}

/* ---------------- capture mechanisms ---------------- */

typedef struct {
    Display *dpy;
    /* shm_long */
    int shmid;
    char *shmaddr;
    XShmSegmentInfo shm;
    XImage *simage;
    /* shm_fresh per capture */
    /* xget */
    XImage *gimage;
    /* composite */
    Window win;
    Window pixmap;
    int redirected;
    int w, h;
    uint8_t *buf;      /* caller-owned capture buffer */
} CapCtx;

static Window find_named(Display *dpy, Window window, const char *name) {
    char *title = NULL;
    if (XFetchName(dpy, window, &title) && title) {
        int match = strcmp(title, name) == 0;
        XFree(title);
        if (match) return window;
    }
    Window root, parent, *children = NULL;
    unsigned int count = 0;
    if (!XQueryTree(dpy, window, &root, &parent, &children, &count)) return None;
    Window found = None;
    for (unsigned int i = 0; i < count && found == None; i++) {
        found = find_named(dpy, children[i], name);
    }
    if (children) XFree(children);
    return found;
}

static CapCtx cap_open(int mech, Window win) {
    CapCtx c;
    memset(&c, 0, sizeof(c));
    c.w = W; c.h = H; c.win = win;
    c.dpy = XOpenDisplay(NULL);
    if (!c.dpy) { fprintf(stderr, "cannot open display\n"); exit(2); }
    c.buf = malloc((size_t)W * H * 4);
    if (mech == 0 || mech == 3) { /* shm_long / shm_xsync */
        c.shmid = shmget(IPC_PRIVATE, (size_t)W * H * 4, IPC_CREAT | 0600);
        c.shmaddr = shmat(c.shmid, NULL, 0);
        c.shm.shmid = c.shmid; c.shm.shmaddr = c.shmaddr; c.shm.readOnly = 0;
        c.simage = XShmCreateImage(c.dpy, DefaultVisual(c.dpy, DefaultScreen(c.dpy)),
                                   DefaultDepth(c.dpy, DefaultScreen(c.dpy)),
                                   ZPixmap, c.shmaddr, &c.shm, W, H);
        XSync(c.dpy, False);
        XShmAttach(c.dpy, &c.shm);
        XSync(c.dpy, False);
    } else if (mech == 4) { /* composite */
        int ev = 0, err = 0;
        if (!XCompositeQueryExtension(c.dpy, &ev, &err)) {
            fprintf(stderr, "no composite\n"); exit(2);
        }
        win = find_named(c.dpy, DefaultRootWindow(c.dpy), "CapHarnessAnim");
        if (win == None) { fprintf(stderr, "anim window not found\n"); exit(2); }
        XCompositeRedirectWindow(c.dpy, win, CompositeRedirectManual);
        c.redirected = 1;
        c.pixmap = XCompositeNameWindowPixmap(c.dpy, win);
        c.win = win;
    }
    return c;
}

/* Capture into c->buf; returns 0 ok. */
static int cap_capture(CapCtx *c, int mech) {
    if (mech == 0 || mech == 3 || mech == 1) {
        int shmid = c->shmid;
        char *addr = c->shmaddr;
        XImage *img = c->simage;
        if (mech == 1) { /* fresh attachment */
            shmid = shmget(IPC_PRIVATE, (size_t)W * H * 4, IPC_CREAT | 0600);
            addr = shmat(shmid, NULL, 0);
            c->shm.shmid = shmid; c->shm.shmaddr = addr; c->shm.readOnly = 0;
            img = XShmCreateImage(c->dpy, DefaultVisual(c->dpy, DefaultScreen(c->dpy)),
                                  DefaultDepth(c->dpy, DefaultScreen(c->dpy)),
                                  ZPixmap, addr, &c->shm, W, H);
            XSync(c->dpy, False);
            XShmAttach(c->dpy, &c->shm);
            XSync(c->dpy, False);
        }
        if (!XShmGetImage(c->dpy, DefaultRootWindow(c->dpy), img, VX, VY, AllPlanes)) return -1;
        if (mech == 3) XSync(c->dpy, False);
        memcpy(c->buf, addr, (size_t)W * H * 4);
        if (mech == 1) {
            XShmDetach(c->dpy, &c->shm);
            XSync(c->dpy, False);
            XDestroyImage(img);
            shmdt(addr);
            shmctl(shmid, IPC_RMID, NULL);
        }
        return 0;
    }
    if (mech == 2) { /* XGetImage */
        if (!c->gimage) {
            c->gimage = XGetImage(c->dpy, DefaultRootWindow(c->dpy), VX, VY, W, H, AllPlanes, ZPixmap);
        } else {
            XPutImage(c->dpy, c->win, DefaultGC(c->dpy, DefaultScreen(c->dpy)),
                      c->gimage, 0, 0, 0, 0, 0, 0); /* no-op placeholder */
            XFree(c->gimage);
            c->gimage = XGetImage(c->dpy, DefaultRootWindow(c->dpy), VX, VY, W, H, AllPlanes, ZPixmap);
        }
        if (!c->gimage) return -1;
        /* convert to BGRA caller buffer */
        for (int y = 0; y < H; y++) {
            const uint32_t *src = (const uint32_t *)c->gimage->data
                                + (size_t)y * (c->gimage->bytes_per_line / 4);
            uint32_t *dst = (uint32_t *)(c->buf + (size_t)y * W * 4);
            for (int x = 0; x < W; x++) dst[x] = src[x];
        }
        return 0;
    }
    if (mech == 4) { /* composite pixmap */
        c->pixmap = XCompositeNameWindowPixmap(c->dpy, c->win);
        XImage *img = XGetImage(c->dpy, c->pixmap, 0, 0, W, H, AllPlanes, ZPixmap);
        if (!img) return -1;
        for (int y = 0; y < H; y++) {
            const uint32_t *src = (const uint32_t *)img->data
                                + (size_t)y * (img->bytes_per_line / 4);
            uint32_t *dst = (uint32_t *)(c->buf + (size_t)y * W * 4);
            for (int x = 0; x < W; x++) dst[x] = src[x];
        }
        XFree(img);
        return 0;
    }
    return -1;
}

/* ---------------- analysis ---------------- */

typedef struct {
    int gens[256];
    int present[256];
    int npresent;
    int unknown;
    /* structure of non-dominant generations */
    int mixed;
    int dom_gen;
    char structure[256];
} Analysis;

static void analyze(const uint8_t *buf, int exclude_x, int exclude_y,
                    int exclude_w, int exclude_h, Analysis *a) {
    int invR = mod_inv(CR), invG = mod_inv(CG), invB = mod_inv(CB);
    memset(a, 0, sizeof(*a));
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            if (exclude_w > 0 &&
                x >= exclude_x && x < exclude_x + exclude_w &&
                y >= exclude_y && y < exclude_y + exclude_h) continue;
            uint32_t p;
            memcpy(&p, buf + ((size_t)y * W + x) * 4, 4);
            int g = decode_pixel(p, x, y, invR, invG, invB);
            if (g < 0) { a->unknown++; continue; }
            if (!a->present[g]) { a->present[g] = 1; a->gens[a->npresent++] = g; }
        }
    }
    if (a->npresent > 1) {
        a->mixed = 1;
        /* dominant = generation with most pixels: approximate via full scan */
        int best = a->gens[0], bestc = -1;
        for (int gi = 0; gi < a->npresent; gi++) {
            int g = a->gens[gi], cnt = 0;
            for (int y = 0; y < H; y += 7) {
                for (int x = 0; x < W; x += 7) {
                    if (exclude_w > 0 &&
                        x >= exclude_x && x < exclude_x + exclude_w &&
                        y >= exclude_y && y < exclude_y + exclude_h) continue;
                    uint32_t p;
                    memcpy(&p, buf + ((size_t)y * W + x) * 4, 4);
                    if (decode_pixel(p, x, y, invR, invG, invB) == g) cnt++;
                }
            }
            if (cnt > bestc) { bestc = cnt; best = g; }
        }
        a->dom_gen = best;
        /* describe structure of minority gens: row bands */
        int n = 0;
        for (int gi = 0; gi < a->npresent && n < 4; gi++) {
            int g = a->gens[gi];
            if (g == best) continue;
            int first_row = -1, last_row = -1, first_col = -1, last_col = -1;
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x += 3) {
                    if (exclude_w > 0 &&
                        x >= exclude_x && x < exclude_x + exclude_w &&
                        y >= exclude_y && y < exclude_y + exclude_h) continue;
                    uint32_t p;
                    memcpy(&p, buf + ((size_t)y * W + x) * 4, 4);
                    if (decode_pixel(p, x, y, invR, invG, invB) != g) continue;
                    if (first_row < 0) first_row = y;
                    last_row = y;
                    if (first_col < 0) first_col = x;
                    last_col = x;
                }
            }
            n += snprintf(a->structure + n, sizeof(a->structure) - n,
                          "%sg=%d rows[%d..%d] cols[%d..%d]",
                          n ? ";" : "", g, first_row, last_row,
                          first_col, last_col);
        }
    }
}

static void dump_ppm(const char *dir, const char *tag, int cap, const uint8_t *buf) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s_cap%d.ppm", dir, tag, cap);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const uint8_t *p = buf + ((size_t)y * W + x) * 4;
            uint8_t rgb[3] = { p[2], p[1], p[0] };
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}

/* ---------------- subcommands ---------------- */

static int run_animate(int argc, char **argv) {
    int gens = argc > 2 ? atoi(argv[2]) : 24;
    int settle = argc > 3 ? atoi(argv[3]) : 250;
    int load_ms = argc > 4 ? atoi(argv[4]) : 0;
    (void)settle; /* pacing is controlled by the capture-side handshake */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) return 2;
    Window root = DefaultRootWindow(dpy);
    XSetWindowAttributes wa;
    wa.override_redirect = True;
    wa.background_pixel = 0;
    Window win = XCreateWindow(dpy, root, VX, VY, W, H, 0,
                               DefaultDepth(dpy, DefaultScreen(dpy)),
                               InputOutput, DefaultVisual(dpy, DefaultScreen(dpy)),
                               CWOverrideRedirect | CWBackPixel, &wa);
    XStoreName(dpy, win, "CapHarnessAnim");
    XSelectInput(dpy, win, ExposureMask);
    XMapWindow(dpy, win);
    XSync(dpy, False);
    for (int i = 0; i < 100; i++) {
        XWindowAttributes a;
        if (XGetWindowAttributes(dpy, win, &a) && a.map_state == IsViewable) break;
        sleep_ms(20);
    }
    pid_t load_pid = -1;
    if (load_ms > 0) {
        char lx[64], ly[64], lw[64], lh[64], lm[64];
        snprintf(lx, sizeof lx, "%d", VX + 50);
        snprintf(ly, sizeof ly, "%d", 50);
        snprintf(lw, sizeof lw, "%d", 300);
        snprintf(lh, sizeof lh, "%d", 300);
        snprintf(lm, sizeof lm, "%d", load_ms);
        load_pid = fork();
        if (load_pid == 0) {
            execl("/proc/self/exe", "cap_harness", "__load", lx, ly, lw, lh, lm,
                  (char *)NULL);
            _exit(3);
        }
    }
    uint32_t *frame = malloc((size_t)W * H * 4);
    GC gc = DefaultGC(dpy, DefaultScreen(dpy));
    XImage *img = XCreateImage(dpy, DefaultVisual(dpy, DefaultScreen(dpy)),
                               DefaultDepth(dpy, DefaultScreen(dpy)), ZPixmap, 0,
                               (char *)frame, W, H, 32, 0);
    if (!img) { fprintf(stderr, "XCreateImage failed\n"); return 2; }
    char line[64];
    for (int g = 0; g < gens; g++) {
        make_frame(frame, W, H, g);
        XPutImage(dpy, win, gc, img, 0, 0, 0, 0, W, H);
        XFlush(dpy);
        printf("GEN %d\n", g);
        fflush(stdout);
        /* Wait for the capture side to finish its probes for this
         * generation before changing the screen again. */
        if (!fgets(line, sizeof line, stdin)) break;
        if (!strncmp(line, "END", 3)) break;
    }
    XDestroyImage(img);
    if (load_pid > 0) kill(load_pid, SIGTERM);
    XUnmapWindow(dpy, win);
    XSync(dpy, False);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}

static int run_load(int argc, char **argv) {
    int x = argc > 2 ? atoi(argv[2]) : 100;
    int y = argc > 3 ? atoi(argv[3]) : 100;
    int w = argc > 4 ? atoi(argv[4]) : 300;
    int h = argc > 5 ? atoi(argv[5]) : 300;
    int ms = argc > 6 ? atoi(argv[6]) : 5000;
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) return 2;
    Window root = DefaultRootWindow(dpy);
    XSetWindowAttributes wa;
    wa.override_redirect = True;
    Window win = XCreateWindow(dpy, root, x, y, w, h, 0,
                               DefaultDepth(dpy, DefaultScreen(dpy)),
                               InputOutput, DefaultVisual(dpy, DefaultScreen(dpy)),
                               CWOverrideRedirect, &wa);
    XSelectInput(dpy, win, ExposureMask);
    XMapWindow(dpy, win);
    XSync(dpy, False);
    uint64_t end = now_ns() + (uint64_t)ms * 1000000ull;
    GC gc = DefaultGC(dpy, DefaultScreen(dpy));
    int i = 0;
    while (now_ns() < end) {
        XSetForeground(dpy, gc, (i++ & 1) ? 0xffffff : 0x000000);
        XFillRectangle(dpy, win, gc, 0, 0, w, h);
        XSync(dpy, False);
    }
    XUnmapWindow(dpy, win);
    XSync(dpy, False);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}

static const char *MECH_NAMES[] = {
    "shm_long", "shm_fresh", "xget", "shm_xsync", "composite"
};

static int run_run(int argc, char **argv) {
    /* The driver may exit before we write our final END line; a broken
     * pipe must not kill the capture process. */
    signal(SIGPIPE, SIG_IGN);
    const char *mech = "shm_long";
    int load = 0, settle_ms = 400, gens = 16;
    const char *out = "results/coherence";
    const char *tag = "run";
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--load") && i + 1 < argc) load = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--settle") && i + 1 < argc) settle_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--gens") && i + 1 < argc) gens = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--tag") && i + 1 < argc) tag = argv[++i];
        else mech = argv[i];
    }
    int mech_id = -1;
    for (int i = 0; i < 5; i++) if (!strcmp(MECH_NAMES[i], mech)) mech_id = i;
    if (mech_id < 0) { fprintf(stderr, "unknown mech %s\n", mech); return 2; }

    /* fork the deterministic driver with two pipes (parent<->child). */
    int c2p[2], p2c[2];
    if (pipe(c2p) || pipe(p2c)) { fprintf(stderr, "pipe failed\n"); return 2; }
    char exe[512];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) { fprintf(stderr, "readlink failed\n"); return 2; }
    exe[n] = 0;
    pid_t drv = fork();
    if (drv == 0) {
        dup2(p2c[0], 0);
        dup2(c2p[1], 1);
        close(c2p[0]); close(c2p[1]); close(p2c[0]); close(p2c[1]);
        char gens_arg[16], settle_arg[16], load_arg[16];
        snprintf(gens_arg, sizeof gens_arg, "%d", gens);
        snprintf(settle_arg, sizeof settle_arg, "%d", settle_ms);
        snprintf(load_arg, sizeof load_arg, "%d", load ? gens * settle_ms * 3 : 0);
        execl(exe, "cap_harness", "__animate", gens_arg, settle_arg, load_arg,
              (char *)NULL);
        _exit(3);
    }
    close(c2p[1]); close(p2c[0]);
    FILE *cstream = fdopen(c2p[0], "r");
    if (!cstream) { fprintf(stderr, "fdopen failed\n"); return 2; }

    /* wait for the anim window to exist */
    Window anim = None;
    for (int i = 0; i < 200 && anim == None; i++) {
        Display *probe = XOpenDisplay(NULL);
        if (probe) {
            anim = find_named(probe, DefaultRootWindow(probe), "CapHarnessAnim");
            XCloseDisplay(probe);
        }
        if (anim == None) sleep_ms(20);
    }
    if (anim == None) { fprintf(stderr, "anim window never appeared\n"); return 2; }
    CapCtx c = cap_open(mech_id, anim);

    Analysis a;
    int cap = 0;
    uint8_t *owned = malloc((size_t)W * H * 4);
    int exclude_x = 50, exclude_y = 50, exclude_w = 300, exclude_h = 300;
    if (!load) exclude_w = 0;

    printf("mech,condition,cap,gen,gens_present,mixed,structure,ownership,"
           "cap_ms,decode_ms,unknown\n");
    char line[64];
    while (fgets(line, sizeof line, cstream)) {
        int gen = atoi(line + 4);
        /* immediate capture: races the compositor's reflection of gen */
        uint64_t t0 = now_ns();
        if (cap_capture(&c, mech_id) != 0) { fprintf(stderr, "capture failed\n"); break; }
        uint64_t cap_ns = now_ns() - t0;
        memcpy(owned, c.buf, (size_t)W * H * 4);
        uint64_t d0 = now_ns();
        memset(&a, 0, sizeof a);
        analyze(owned, exclude_x, exclude_y, exclude_w, exclude_h, &a);
        uint64_t dec_ms = (now_ns() - d0) / 1000000;
        printf("%s,immediate,%d,%d,%d,%d,%s,,%llu,%llu,%d\n",
               mech, cap, gen, a.npresent, a.mixed,
               a.mixed ? a.structure : "-",
               (unsigned long long)(cap_ns / 1000000),
               (unsigned long long)dec_ms, a.unknown);
        if (a.mixed || a.unknown) dump_ppm(out, tag, cap * 2, owned);

        /* settled capture: compositor has reflected gen */
        sleep_ms(settle_ms);
        t0 = now_ns();
        if (cap_capture(&c, mech_id) != 0) { fprintf(stderr, "capture failed\n"); break; }
        cap_ns = now_ns() - t0;
        memcpy(owned, c.buf, (size_t)W * H * 4);
        d0 = now_ns();
        memset(&a, 0, sizeof a);
        analyze(owned, exclude_x, exclude_y, exclude_w, exclude_h, &a);
        dec_ms = (now_ns() - d0) / 1000000;
        printf("%s,settled,%d,%d,%d,%d,%s,,%llu,%llu,%d\n",
               mech, cap, gen, a.npresent, a.mixed,
               a.mixed ? a.structure : "-",
               (unsigned long long)(cap_ns / 1000000),
               (unsigned long long)dec_ms, a.unknown);
        if (a.mixed || a.unknown) dump_ppm(out, tag, cap * 2 + 1, owned);

        /* ownership probe: let the driver advance the screen with no
         * capture request issued, then check the backing store. */
        dprintf(p2c[1], "ADV\n");
        sleep_ms(250);
        const char *owner = "n/a";
        if (mech_id == 0 || mech_id == 3) {
            owner = (memcmp(c.shmaddr, c.buf, (size_t)W * H * 4) == 0)
                  ? "immutable" : "VIOLATED";
        } else if (mech_id == 2 && c.gimage) {
            int same = 1;
            for (int y = 0; y < H && same; y++) {
                const uint32_t *s = (const uint32_t *)c.gimage->data
                                  + (size_t)y * (c.gimage->bytes_per_line / 4);
                const uint32_t *d = (const uint32_t *)(c.buf + (size_t)y * W * 4);
                for (int x = 0; x < W; x++) if (s[x] != d[x]) { same = 0; break; }
            }
            owner = same ? "immutable" : "VIOLATED";
        }
        printf("%s,ownership,%d,%d,-,-,-,%s,,,%s\n", mech, cap, gen, owner, "");
        cap++;
    }
    dprintf(p2c[1], "END\n");
    close(p2c[1]);
    fclose(cstream);
    kill(drv, SIGTERM);
    waitpid(drv, NULL, 0);
    free(owned);
    XCloseDisplay(c.dpy);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "__animate")) return run_animate(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "__load")) return run_load(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "run")) return run_run(argc, argv);
    fprintf(stderr, "usage: cap_harness __animate G SETTLE [LOAD_MS] | __load X Y W H MS\n");
    return 2;
}
