#ifndef USB_DISPLAY_TILES_H
#define USB_DISPLAY_TILES_H

#include <stddef.h>
#include <stdint.h>

/* E1: exact 64x64 dirty-tile comparison against the receiver's expected
 * framebuffer state. Pure logic: no X11, no sockets, no globals. */
#define TILE_SIZE 64

typedef struct {
    uint8_t *pixels;      /* width*height*4 tightly packed BGRA8888 */
    size_t pixels_bytes;
    int width, height;    /* framebuffer dimensions (unpadded) */
    int tiles_x, tiles_y;
    int tile_count;
    int valid;            /* 0 => receiver state unknown; full-frame resync required */
} TileState;

typedef struct {
    uint32_t x, y, width, height;
} TileRect;

void tile_state_free(TileState *state);
int tile_state_init(TileState *state, int width, int height);
int tile_rect_for_index(const TileState *state, int index, TileRect *rect);

/* Exact per-tile comparison of `captured` against the expected state.
 * Changed rectangles are filled into `rects` in row-major tile order, at
 * most max_rects of them. Returns the number of changed tiles, or -1 if
 * more tiles differ than max_rects (bounds violation). Passing rects=NULL
 * performs a count-only pass with no bound. `changed_pixels` (optional)
 * receives the summed area of changed tiles. The reference state itself is
 * not modified; callers commit rectangles only after successful send. */
int tile_diff_count(const TileState *reference,
                    const uint8_t *captured,
                    TileRect *rects, int max_rects,
                    uint64_t *changed_pixels);

/* Copy the pixels of `rect` out of a strided BGRA8888 framebuffer into a
 * tightly packed row-major buffer (row stride = rect->width * 4).
 *
 * The wire protocol (protocol.h) defines a rectangle update payload as the
 * packed rows of the rectangle. A rectangle inside a framebuffer whose
 * width exceeds the rectangle width is NOT contiguous in memory, so
 * senders MUST gather each rectangle through this function before putting
 * it on the wire. Passing `pixels + ((y * fb_width) + x) * 4` with
 * length width*height*4 transmits a contiguous raster span that bleeds
 * across framebuffer rows instead of the tile.
 *
 * `pixels`: source framebuffer, row stride fb_width * 4 bytes.
 * `out`:    destination buffer, at least rect->width * rect->height * 4. */
void tile_gather_pixels(const uint8_t *pixels, int fb_width,
                        const TileRect *rect, uint8_t *out);

#endif
