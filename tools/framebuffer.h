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
    uint64_t verify_ns;
    uint32_t verify_retries;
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
    /* Capture verification: a second MIT-SHM attachment takes an
     * independent copy of the same region; two captures are accepted only
     * when byte-identical, so a copy that raced a server repaint is
     * rejected and retried (bounded). Never loads modules or restarts X. */
    int verify_attempts;
    int verify_retries_total;
    int vshmid;
    XShmSegmentInfo vshm;
    XImage *vimage;
} Framebuffer;

int framebuffer_open(Framebuffer *framebuffer, int x, int y, int width, int height);
int framebuffer_capture(Framebuffer *framebuffer, FramebufferTiming *timing);
void framebuffer_close(Framebuffer *framebuffer);
int framebuffer_write_ppm(const Framebuffer *framebuffer, const char *path);
uint64_t framebuffer_monotonic_ns(void);
uint64_t framebuffer_realtime_ns(void);

/* Enable capture verification with at most `attempts` independent verify
 * captures per frame. Returns 0 on success. */
int framebuffer_enable_verify(Framebuffer *framebuffer, int attempts);

#endif
