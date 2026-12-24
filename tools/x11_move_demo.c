#define _GNU_SOURCE
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Deterministic test fixture for the E1.2 move test: one titled window with
 * four solid-color quadrants that the test drags between the physical
 * display and the virtual (VKMS) display. The window lives exactly as long
 * as this process does (destroyed when the client connection closes), so
 * test cleanup is "terminate the held subprocess handle".
 *
 * usage: x11_move_demo show [X Y]   create+map the window and wait
 *        x11_move_demo move X Y     move the existing window
 *        x11_move_demo geometry     print the window geometry
 */
#define TITLE "UsbDisplayMoveDemo"
#define WW 400
#define WH 300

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

static void paint(Display *dpy, Window win) {
    static const char *colors[] = {"red", "lime", "blue", "white"};
    Colormap cmap = DefaultColormap(dpy, DefaultScreen(dpy));
    GC gc = DefaultGC(dpy, DefaultScreen(dpy));
    for (int q = 0; q < 4; q++) {
        XColor actual;
        if (!XParseColor(dpy, cmap, colors[q], &actual) ||
            !XAllocColor(dpy, cmap, &actual)) {
            fprintf(stderr, "color allocation failed: %s\n", colors[q]);
            continue;
        }
        XSetForeground(dpy, gc, actual.pixel);
        int x = (q & 1) ? WW / 2 : 0;
        int y = (q & 2) ? WH / 2 : 0;
        XFillRectangle(dpy, win, gc, x, y, WW / 2, WH / 2);
    }
}

static void print_geometry(Display *dpy, Window win) {
    XWindowAttributes attributes;
    if (XGetWindowAttributes(dpy, win, &attributes)) {
        printf("window=0x%lx x=%d y=%d width=%d height=%d\n",
               (unsigned long)win, attributes.x, attributes.y,
               attributes.width, attributes.height);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s show [X Y] | move X Y | geometry\n", argv[0]);
        return 2;
    }
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "cannot open X display\n"); return 1; }

    if (strcmp(argv[1], "show") == 0) {
        int x = (argc > 2) ? atoi(argv[2]) : 100;
        int y = (argc > 3) ? atoi(argv[3]) : 100;
        Window existing = find_named(dpy, DefaultRootWindow(dpy), TITLE);
        Window win = existing;
        if (win == None) {
            win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), x, y,
                                      WW, WH, 0, 0, 0);
            XStoreName(dpy, win, TITLE);
        } else {
            XMoveWindow(dpy, win, x, y);
        }
        XMapWindow(dpy, win);
        XSync(dpy, False);
        paint(dpy, win);
        XSync(dpy, False);
        print_geometry(dpy, win);
        fflush(stdout);
        /* Stay alive so the window persists; the X server destroys the
         * window when this process exits (test cleanup = terminate). */
        for (;;) pause();
        return 0;
    }

    Window win = find_named(dpy, DefaultRootWindow(dpy), TITLE);
    if (win == None) { fprintf(stderr, "window not found: %s\n", TITLE); return 1; }
    if (strcmp(argv[1], "move") == 0) {
        if (argc < 4) { fprintf(stderr, "move requires X Y\n"); return 2; }
        XMoveWindow(dpy, win, atoi(argv[2]), atoi(argv[3]));
        XSync(dpy, False);
        print_geometry(dpy, win);
    } else if (strcmp(argv[1], "geometry") == 0) {
        print_geometry(dpy, win);
    } else {
        fprintf(stderr, "unknown command: %s\n", argv[1]);
        return 2;
    }
    XCloseDisplay(dpy);
    return 0;
}
