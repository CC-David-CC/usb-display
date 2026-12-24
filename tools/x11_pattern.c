#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested = 0;
static void request_stop(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

static unsigned long pack_pixel(Visual *visual, unsigned int red,
                                unsigned int green, unsigned int blue) {
    unsigned long pixel = 0;
    unsigned int shift;
    shift = (unsigned int)__builtin_ctz(visual->red_mask);
    pixel |= ((unsigned long)(red * (visual->red_mask >> shift) / 255) << shift) & visual->red_mask;
    shift = (unsigned int)__builtin_ctz(visual->green_mask);
    pixel |= ((unsigned long)(green * (visual->green_mask >> shift) / 255) << shift) & visual->green_mask;
    shift = (unsigned int)__builtin_ctz(visual->blue_mask);
    pixel |= ((unsigned long)(blue * (visual->blue_mask >> shift) / 255) << shift) & visual->blue_mask;
    return pixel;
}

int main(void) {
    const int x = 3240, y = 0, width = 3120, height = 1440;
    Display *display = XOpenDisplay(NULL);
    if (!display) { fprintf(stderr, "cannot open X display\n"); return 1; }
    int screen = DefaultScreen(display);
    Window root = DefaultRootWindow(display);
    Visual *visual = DefaultVisual(display, screen);
    XSetWindowAttributes attributes = {0};
    attributes.override_redirect = True;
    attributes.background_pixel = BlackPixel(display, screen);
    attributes.event_mask = NoEventMask;
    Window window = XCreateWindow(display, root, x, y, width, height, 0,
                                  DefaultDepth(display, screen), InputOutput, visual,
                                  CWOverrideRedirect | CWBackPixel | CWEventMask,
                                  &attributes);
    if (!window) { fprintf(stderr, "XCreateWindow failed\n"); return 1; }
    XStoreName(display, window, "USBDisplayDeterministicPattern");
    Pixmap blank = XCreatePixmap(display, root, 1, 1, 1);
    XColor black = {0}, white = {0};
    Cursor cursor = XCreatePixmapCursor(display, blank, blank, &black, &white, 0, 0);
    XDefineCursor(display, window, cursor);
    XFreeCursor(display, cursor);
    XFreePixmap(display, blank);
    XMapRaised(display, window);
    GC gc = XCreateGC(display, window, 0, NULL);
    XImage *image = XCreateImage(display, visual, DefaultDepth(display, screen),
                                 ZPixmap, 0, NULL, width, height, 32, 0);
    if (!image) { fprintf(stderr, "XCreateImage failed\n"); return 1; }
    image->data = calloc((size_t)image->bytes_per_line, (size_t)height);
    if (!image->data) { fprintf(stderr, "pattern allocation failed\n"); return 1; }
    for (int py = 0; py < height; py++) {
        for (int px = 0; px < width; px++) {
            unsigned int red = (unsigned int)(px * 255 / (width - 1));
            unsigned int green = (unsigned int)(py * 255 / (height - 1));
            unsigned int blue = (((px / 120) + (py / 120)) & 1) ? 255 : 0;
            XPutPixel(image, px, py, pack_pixel(visual, red, green, blue));
        }
    }
    XPutImage(display, window, gc, image, 0, 0, 0, 0, width, height);
    XSync(display, False);
    printf("window=0x%lx x=%d y=%d width=%d height=%d\n",
           (unsigned long)window, x, y, width, height);
    fflush(stdout);
    signal(SIGTERM, request_stop);
    signal(SIGINT, request_stop);
    while (!stop_requested) pause();
    XDestroyImage(image);
    XDestroyWindow(display, window);
    XCloseDisplay(display);
    return 0;
}
