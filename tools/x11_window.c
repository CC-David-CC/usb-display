#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    for (unsigned int i = 0; i < count; i++) {
        found = find_named(dpy, children[i], name);
        if (found != None) break;
    }
    if (children) XFree(children);
    return found;
}

static Window top_level(Display *dpy, Window window) {
    Window root = DefaultRootWindow(dpy);
    Window current = window;
    for (int depth = 0; depth < 32; depth++) {
        Window r, parent, *children = NULL;
        unsigned int count = 0;
        if (!XQueryTree(dpy, current, &r, &parent, &children, &count)) break;
        if (children) XFree(children);
        if (parent == None || parent == root || parent == current) break;
        current = parent;
    }
    return current;
}

static void print_geometry(Display *dpy, Window window, const char *label) {
    XWindowAttributes attributes;
    if (XGetWindowAttributes(dpy, window, &attributes)) {
        printf("%s=0x%lx x=%d y=%d width=%d height=%d\n", label,
               (unsigned long)window, attributes.x, attributes.y,
               attributes.width, attributes.height);
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s geometry|move|close TITLE [X Y]\n", argv[0]);
        return 2;
    }
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "cannot open X display\n"); return 1; }
    Window window = find_named(dpy, DefaultRootWindow(dpy), argv[2]);
    if (window == None) { fprintf(stderr, "window not found: %s\n", argv[2]); return 1; }
    if (strcmp(argv[1], "geometry") == 0) {
        print_geometry(dpy, window, "client");
        print_geometry(dpy, top_level(dpy, window), "top_level");
    } else if (strcmp(argv[1], "move") == 0 && argc >= 5) {
        int x = atoi(argv[3]), y = atoi(argv[4]);
        Window top = top_level(dpy, window);
        XMoveWindow(dpy, top, x, y);
        XRaiseWindow(dpy, top);
        XSync(dpy, False);
        print_geometry(dpy, window, "client");
        print_geometry(dpy, top, "top_level");
    } else if (strcmp(argv[1], "close") == 0) {
        XEvent event;
        memset(&event, 0, sizeof(event));
        event.xclient.type = ClientMessage;
        event.xclient.window = window;
        event.xclient.message_type = XInternAtom(dpy, "WM_PROTOCOLS", False);
        event.xclient.format = 32;
        event.xclient.data.l[0] = (long)XInternAtom(dpy, "WM_DELETE_WINDOW", False);
        event.xclient.data.l[1] = CurrentTime;
        XSendEvent(dpy, window, False, NoEventMask, &event);
        XSync(dpy, False);
        printf("close_requested=0x%lx\n", (unsigned long)window);
    } else {
        fprintf(stderr, "invalid arguments\n"); return 2;
    }
    XCloseDisplay(dpy);
    return 0;
}
