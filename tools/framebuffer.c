#define _GNU_SOURCE
#include "framebuffer.h"
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>

uint64_t framebuffer_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

uint64_t framebuffer_realtime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static unsigned char channel(unsigned long pixel, unsigned long mask) {
    if (!mask) return 0;
    unsigned int shift = (unsigned int)__builtin_ctzl(mask);
    unsigned long maximum = mask >> shift;
    unsigned long value = (pixel & mask) >> shift;
    return (unsigned char)((value * 255 + maximum / 2) / maximum);
}

static int use_fast_path(const Framebuffer *framebuffer) {
    const XImage *image = framebuffer->image;
    const Visual *visual = framebuffer->visual;
    return image->bits_per_pixel == 32 && image->byte_order == LSBFirst &&
           visual->red_mask == 0xff0000 && visual->green_mask == 0xff00 &&
           visual->blue_mask == 0xff && image->bytes_per_line >= framebuffer->width * 4;
}

/* Both current callers are single-threaded and own their X connection.
 * XSetErrorHandler is process-global: serialize these scopes if threading is added. */
static int x_error_code;
static int capture_x_error(Display *display, XErrorEvent *event) {
    char message[256];
    XGetErrorText(display, event->error_code, message, sizeof(message));
    fprintf(stderr, "X11 error: %s request=%u minor=%u serial=%lu\n",
            message, event->request_code, event->minor_code, event->serial);
    x_error_code = event->error_code;
    return 0;
}

int framebuffer_open(Framebuffer *framebuffer, int x, int y, int width, int height) {
    memset(framebuffer, 0, sizeof(*framebuffer));
    framebuffer->shmid = -1;
    framebuffer->x = x;
    framebuffer->y = y;
    framebuffer->width = width;
    framebuffer->height = height;
    if (width <= 0 || height <= 0) return -1;
    if ((size_t)width > SIZE_MAX / 4 / (size_t)height) return -1;

    framebuffer->display = XOpenDisplay(NULL);
    if (!framebuffer->display) {
        fprintf(stderr, "cannot open X display\n");
        return -1;
    }
    framebuffer->screen = DefaultScreen(framebuffer->display);
    framebuffer->root = DefaultRootWindow(framebuffer->display);
    framebuffer->visual = DefaultVisual(framebuffer->display, framebuffer->screen);
    if (!XShmQueryExtension(framebuffer->display)) {
        fprintf(stderr, "MIT-SHM is not available\n");
        return -1;
    }
    int major = 0, minor = 0;
    Bool shared_pixmaps = False;
    if (!XShmQueryVersion(framebuffer->display, &major, &minor, &shared_pixmaps)) {
        fprintf(stderr, "cannot query MIT-SHM version\n");
        return -1;
    }
    fprintf(stderr, "MIT-SHM version=%d.%d shared_pixmaps=%s\n",
            major, minor, shared_pixmaps ? "yes" : "no");

    XImage *probe = XCreateImage(framebuffer->display, framebuffer->visual,
                                 DefaultDepth(framebuffer->display, framebuffer->screen),
                                 ZPixmap, 0, NULL, (unsigned)width, (unsigned)height,
                                 32, 0);
    if (!probe) {
        fprintf(stderr, "XCreateImage failed\n");
        return -1;
    }
    framebuffer->shared_size = (size_t)probe->bytes_per_line * (size_t)height;
    int depth = probe->depth;
    int bits_per_pixel = probe->bits_per_pixel;
    int bytes_per_line = probe->bytes_per_line;
    XDestroyImage(probe);
    if (framebuffer->shared_size == 0 ||
        framebuffer->shared_size > (size_t)1024 * 1024 * 1024) {
        fprintf(stderr, "invalid shared-memory size\n");
        return -1;
    }

    framebuffer->pixels = malloc((size_t)width * (size_t)height * 4);
    if (!framebuffer->pixels) {
        fprintf(stderr, "framebuffer allocation failed\n");
        return -1;
    }

    framebuffer->shmid = shmget(IPC_PRIVATE, framebuffer->shared_size, IPC_CREAT | 0600);
    if (framebuffer->shmid < 0) {
        perror("shmget");
        return -1;
    }
    framebuffer->shm.shmid = framebuffer->shmid;
    framebuffer->shm.shmaddr = shmat(framebuffer->shmid, NULL, 0);
    if (framebuffer->shm.shmaddr == (char *)-1) {
        framebuffer->shm.shmaddr = NULL;
        perror("shmat");
        return -1;
    }
    framebuffer->shm.readOnly = False;
    framebuffer->image = XShmCreateImage(framebuffer->display, framebuffer->visual,
                                         depth, ZPixmap, framebuffer->shm.shmaddr,
                                         &framebuffer->shm, (unsigned)width,
                                         (unsigned)height);
    if (!framebuffer->image) {
        fprintf(stderr, "XShmCreateImage failed\n");
        return -1;
    }
    XSync(framebuffer->display, False);
    x_error_code = 0;
    XErrorHandler previous = XSetErrorHandler(capture_x_error);
    Bool queued = XShmAttach(framebuffer->display, &framebuffer->shm);
    XSync(framebuffer->display, False);
    XSetErrorHandler(previous);
    if (!queued || x_error_code) {
        fprintf(stderr, "XShmAttach rejected: shmid=%d error=%d\n",
                framebuffer->shmid, x_error_code);
        return -1;
    }
    framebuffer->attached = 1;
    fprintf(stderr, "XShmAttach confirmed: shmid=%d\n", framebuffer->shmid);
    /* Mark for deletion only after both sides have attached. Linux retains
       the segment until the final attachment is released. */
    if (shmctl(framebuffer->shmid, IPC_RMID, NULL) == 0)
        framebuffer->shmid = -1;
    else
        perror("shmctl IPC_RMID (will retry during cleanup)");
    framebuffer->fast_path = use_fast_path(framebuffer);
    framebuffer->vshmid = -1;
    {
        int event_base = 0, error_base = 0;
        framebuffer->fixes = XFixesQueryExtension(framebuffer->display,
                                                  &event_base, &error_base);
        if (!framebuffer->fixes)
            fprintf(stderr, "XFIXES unavailable; pointer will not be composited\n");
    }
    fprintf(stderr,
            "capture region=%d,%d %dx%d depth=%d bpp=%d stride=%d shared_bytes=%zu bgra_bytes=%zu fast_path=%s\n",
            x, y, width, height, depth, bits_per_pixel, bytes_per_line,
            framebuffer->shared_size, (size_t)width * (size_t)height * 4,
            framebuffer->fast_path ? "yes" : "no");
    return 0;
}

/* XShmGetImage captures window pixels but not the hardware cursor overlay.
 * Composite the pointer into the captured BGRA buffer so the streamed
 * framebuffer shows where the mouse actually is. Host-side rendering only:
 * the wire format and the receiver are unchanged. */
static void framebuffer_composite_pointer(Framebuffer *framebuffer) {
    if (!framebuffer->fixes) return;
    Window root_ret, child_ret;
    int root_x, root_y, win_x, win_y;
    unsigned int mask;
    if (!XQueryPointer(framebuffer->display, framebuffer->root, &root_ret, &child_ret,
                       &root_x, &root_y, &win_x, &win_y, &mask))
        return;
    /* Pointer hotspot in capture-region-local coordinates. */
    int lx = root_x - framebuffer->x;
    int ly = root_y - framebuffer->y;
    if (lx < 0 || ly < 0 || lx >= framebuffer->width || ly >= framebuffer->height)
        return;
    XFixesCursorImage *cursor = XFixesGetCursorImage(framebuffer->display);
    if (!cursor)
        return;
    int cw = (int)cursor->width;
    int ch = (int)cursor->height;
    /* cursor->x/y is the hotspot position on the root window (verified
     * against XQueryPointer); derive the image top-left from the hotspot. */
    int cx = lx - (int)cursor->xhot;
    int cy = ly - (int)cursor->yhot;
    for (int y = 0; y < ch; y++) {
        int fy = cy + y;
        if (fy < 0 || fy >= framebuffer->height) continue;
        for (int x = 0; x < cw; x++) {
            int fx = cx + x;
            if (fx < 0 || fx >= framebuffer->width) continue;
            unsigned long pixel = cursor->pixels[(size_t)y * (size_t)cw + (size_t)x];
            unsigned int alpha = (unsigned int)((pixel >> 24) & 0xffu);
            if (alpha == 0) continue;
            unsigned int sr = (unsigned int)((pixel >> 16) & 0xffu);
            unsigned int sg = (unsigned int)((pixel >> 8) & 0xffu);
            unsigned int sb = (unsigned int)(pixel & 0xffu);
            uint8_t *dst = framebuffer->pixels
                         + ((size_t)fy * (size_t)framebuffer->width + (size_t)fx) * 4;
            if (alpha == 255) {
                dst[0] = (uint8_t)sb;
                dst[1] = (uint8_t)sg;
                dst[2] = (uint8_t)sr;
                dst[3] = 255;
            } else {
                unsigned int inv = 255u - alpha;
                dst[0] = (uint8_t)((sb * alpha + dst[0] * inv) / 255u);
                dst[1] = (uint8_t)((sg * alpha + dst[1] * inv) / 255u);
                dst[2] = (uint8_t)((sr * alpha + dst[2] * inv) / 255u);
                dst[3] = 255;
            }
        }
    }
    /* Pixel data is allocated inline with the struct (single block, verified
     * by pointer-delta probe and a 20k-iteration stress under MALLOC_CHECK_);
     * XFree(cursor) releases both. */
    XFree(cursor);
}

/* Compare the tightly packed row bytes of two captured images. */
static int images_equal(const Framebuffer *fb, XImage *a, XImage *b) {
    size_t row_bytes = (size_t)fb->width * 4;
    for (int y = 0; y < fb->height; y++) {
        const char *pa = (const char *)a->data + (size_t)y * a->bytes_per_line;
        const char *pb = (const char *)b->data + (size_t)y * b->bytes_per_line;
        if (memcmp(pa, pb, row_bytes) != 0) return 0;
    }
    return 1;
}

int framebuffer_enable_verify(Framebuffer *fb, int attempts) {
    if (attempts <= 0) return 0;
    size_t size = (size_t)fb->image->bytes_per_line * (size_t)fb->height;
    int shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
    if (shmid < 0) { perror("verify shmget"); return -1; }
    char *addr = shmat(shmid, NULL, 0);
    if (addr == (char *)-1) {
        perror("verify shmat");
        shmctl(shmid, IPC_RMID, NULL);
        return -1;
    }
    fb->vshm.shmid = shmid;
    fb->vshm.shmaddr = addr;
    fb->vshm.readOnly = False;
    fb->vimage = XShmCreateImage(fb->display, fb->visual,
                                 fb->image->depth, ZPixmap, addr, &fb->vshm,
                                 (unsigned)fb->width, (unsigned)fb->height);
    if (!fb->vimage) {
        fprintf(stderr, "verify XShmCreateImage failed\n");
        shmdt(addr);
        shmctl(shmid, IPC_RMID, NULL);
        return -1;
    }
    XSync(fb->display, False);
    XErrorHandler previous = XSetErrorHandler(capture_x_error);
    x_error_code = 0;
    Bool queued = XShmAttach(fb->display, &fb->vshm);
    XSync(fb->display, False);
    XSetErrorHandler(previous);
    (void)queued;
    if (x_error_code) {
        fprintf(stderr, "verify XShmAttach rejected: shmid=%d error=%d\n",
                shmid, x_error_code);
        XShmDetach(fb->display, &fb->vshm);
        XSync(fb->display, False);
        XDestroyImage(fb->vimage);
        fb->vimage = NULL;
        shmdt(addr);
        shmctl(shmid, IPC_RMID, NULL);
        return -1;
    }
    fb->vshmid = shmid;
    if (shmctl(shmid, IPC_RMID, NULL) == 0) fb->vshmid = -1;
    fb->verify_attempts = attempts;
    fprintf(stderr, "capture verification enabled: attempts=%d\n", attempts);
    return 0;
}

int framebuffer_capture(Framebuffer *framebuffer, FramebufferTiming *timing) {
    uint64_t start = framebuffer_monotonic_ns();
    if (!XShmGetImage(framebuffer->display, framebuffer->root, framebuffer->image,
                      framebuffer->x, framebuffer->y, AllPlanes)) {
        fprintf(stderr, "XShmGetImage failed\n");
        return -1;
    }
    uint32_t verify_retries = 0;
    uint64_t verify_start = 0;
    if (framebuffer->verify_attempts > 0) {
        verify_start = framebuffer_monotonic_ns();
        for (;;) {
            if (!XShmGetImage(framebuffer->display, framebuffer->root,
                              framebuffer->vimage, framebuffer->x,
                              framebuffer->y, AllPlanes)) {
                fprintf(stderr, "verify XShmGetImage failed\n");
                return -1;
            }
            if (images_equal(framebuffer, framebuffer->image,
                             framebuffer->vimage)) {
                break;
            }
            verify_retries++;
            if ((int)verify_retries >= framebuffer->verify_attempts) {
                break; /* bounded: accept the latest capture anyway */
            }
            if (!XShmGetImage(framebuffer->display, framebuffer->root,
                              framebuffer->image, framebuffer->x,
                              framebuffer->y, AllPlanes)) {
                fprintf(stderr, "XShmGetImage failed\n");
                return -1;
            }
        }
        framebuffer->verify_retries_total += verify_retries;
        timing->verify_ns = framebuffer_monotonic_ns() - verify_start;
        timing->verify_retries = verify_retries;
    }
    uint64_t captured = framebuffer_monotonic_ns();

    if (framebuffer->fast_path) {
        /* X11's little-endian XRGB8888 bytes are B,G,R,X.  Reuse them as
         * BGRA8888 and replace only the unused X byte with opaque alpha. */
        for (int y = 0; y < framebuffer->height; y++) {
            const uint8_t *source = (const uint8_t *)framebuffer->image->data
                                  + (size_t)y * (size_t)framebuffer->image->bytes_per_line;
            uint8_t *destination = framebuffer->pixels
                                 + (size_t)y * (size_t)framebuffer->width * 4;
            memcpy(destination, source, (size_t)framebuffer->width * 4);
            for (int x = 3; x < framebuffer->width * 4; x += 4) destination[x] = 255;
        }
    } else {
        for (int y = 0; y < framebuffer->height; y++) {
            for (int x = 0; x < framebuffer->width; x++) {
                unsigned long pixel = XGetPixel(framebuffer->image, x, y);
                size_t offset = ((size_t)y * (size_t)framebuffer->width + (size_t)x) * 4;
                framebuffer->pixels[offset] = channel(pixel, framebuffer->visual->blue_mask);
                framebuffer->pixels[offset + 1] = channel(pixel, framebuffer->visual->green_mask);
                framebuffer->pixels[offset + 2] = channel(pixel, framebuffer->visual->red_mask);
                framebuffer->pixels[offset + 3] = 255;
            }
        }
    }
    framebuffer_composite_pointer(framebuffer);
    uint64_t converted = framebuffer_monotonic_ns();
    timing->capture_ns = captured - start;
    timing->convert_ns = converted - captured;
    return 0;
}

void framebuffer_close(Framebuffer *framebuffer) {
    if (framebuffer->display && framebuffer->vimage) {
        XErrorHandler previous = XSetErrorHandler(capture_x_error);
        XShmDetach(framebuffer->display, &framebuffer->vshm);
        XSync(framebuffer->display, False);
        XSetErrorHandler(previous);
        XDestroyImage(framebuffer->vimage);
        framebuffer->vimage = NULL;
    }
    if (framebuffer->vshm.shmaddr && framebuffer->vshm.shmaddr != (char *)-1) {
        shmdt(framebuffer->vshm.shmaddr);
        framebuffer->vshm.shmaddr = NULL;
    }
    if (framebuffer->vshmid >= 0) {
        shmctl(framebuffer->vshmid, IPC_RMID, NULL);
        framebuffer->vshmid = -1;
    }
    if (framebuffer->display && framebuffer->attached) {
        XErrorHandler previous = XSetErrorHandler(capture_x_error);
        XShmDetach(framebuffer->display, &framebuffer->shm);
        XSync(framebuffer->display, False);
        XSetErrorHandler(previous);
    }
    if (framebuffer->image) {
        framebuffer->image->data = NULL; /* SysV mapping is owned by shmdt. */
        XDestroyImage(framebuffer->image);
    }
    if (framebuffer->shm.shmaddr) shmdt(framebuffer->shm.shmaddr);
    if (framebuffer->shmid >= 0) shmctl(framebuffer->shmid, IPC_RMID, NULL);
    free(framebuffer->pixels);
    if (framebuffer->display) XCloseDisplay(framebuffer->display);
    memset(framebuffer, 0, sizeof(*framebuffer));
    framebuffer->shmid = -1;
}

int framebuffer_write_ppm(const Framebuffer *framebuffer, const char *path) {
    FILE *file = fopen(path, "wb");
    if (!file) {
        perror(path);
        return -1;
    }
    if (fprintf(file, "P6\n%d %d\n255\n", framebuffer->width, framebuffer->height) < 0) {
        fclose(file);
        return -1;
    }
    size_t row_bytes = (size_t)framebuffer->width * 3;
    uint8_t *row = malloc(row_bytes);
    if (!row) {
        fclose(file);
        return -1;
    }
    for (int y = 0; y < framebuffer->height; y++) {
        const uint8_t *source = framebuffer->pixels
                              + (size_t)y * (size_t)framebuffer->width * 4;
        for (int x = 0; x < framebuffer->width; x++) {
            row[(size_t)x * 3] = source[(size_t)x * 4 + 2];
            row[(size_t)x * 3 + 1] = source[(size_t)x * 4 + 1];
            row[(size_t)x * 3 + 2] = source[(size_t)x * 4];
        }
        if (fwrite(row, 1, row_bytes, file) != row_bytes) {
            free(row);
            fclose(file);
            return -1;
        }
    }
    free(row);
    if (fclose(file) != 0) return -1;
    return 0;
}
