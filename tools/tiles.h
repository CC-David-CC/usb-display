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

#endif
