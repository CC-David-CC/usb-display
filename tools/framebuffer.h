#ifndef USB_DISPLAY_FRAMEBUFFER_H
#define USB_DISPLAY_FRAMEBUFFER_H

#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <stddef.h>
#include <stdint.h>

#define FRAMEBUFFER_FORMAT_BGRA8888 1U

typedef struct {
    uint64_t capture_ns;
    uint64_t convert_ns;
} FramebufferTiming;

typedef struct {
    Display *display;
    Window root;
    Visual *visual;
    int screen;
    int x, y, width, height;
    XImage *image;
    XShmSegmentInfo shm;
    int shmid;
    int attached;
    size_t shared_size;
    /* Tightly packed BGRA8888 bytes, suitable for the wire format. */
    uint8_t *pixels;
    int fast_path;
    /* XFIXES extension availability (pointer compositing). */
    int fixes;
} Framebuffer;

int framebuffer_open(Framebuffer *framebuffer, int x, int y, int width, int height);
int framebuffer_capture(Framebuffer *framebuffer, FramebufferTiming *timing);
void framebuffer_close(Framebuffer *framebuffer);
int framebuffer_write_ppm(const Framebuffer *framebuffer, const char *path);
uint64_t framebuffer_monotonic_ns(void);
uint64_t framebuffer_realtime_ns(void);

#endif
