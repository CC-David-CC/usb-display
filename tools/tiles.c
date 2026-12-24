#define _GNU_SOURCE
#include "tiles.h"

#include <stdlib.h>
#include <string.h>

void tile_state_free(TileState *state) {
    if (!state) return;
    free(state->pixels);
    memset(state, 0, sizeof(*state));
}

int tile_state_init(TileState *state, int width, int height) {
    memset(state, 0, sizeof(*state));
    if (!state || width <= 0 || height <= 0) return 0;
    state->width = width;
    state->height = height;
    state->tiles_x = (width + TILE_SIZE - 1) / TILE_SIZE;
    state->tiles_y = (height + TILE_SIZE - 1) / TILE_SIZE;
    state->tile_count = state->tiles_x * state->tiles_y;
    state->pixels_bytes = (size_t)width * (size_t)height * 4;
    state->pixels = malloc(state->pixels_bytes);
    return state->pixels != NULL;
}

int tile_rect_for_index(const TileState *state, int index, TileRect *rect) {
    int tx, ty;
    if (!state || !rect) return 0;
    if (index < 0 || index >= state->tile_count) return 0;
    tx = index % state->tiles_x;
    ty = index / state->tiles_x;
    rect->x = (uint32_t)(tx * TILE_SIZE);
    rect->y = (uint32_t)(ty * TILE_SIZE);
    rect->width = (uint32_t)TILE_SIZE;
    rect->height = (uint32_t)TILE_SIZE;
    /* Clamp edge tiles to the real framebuffer dimensions, not to the
     * padded tile-grid dimensions (tiles_x*TILE_SIZE may exceed width). */
    if (rect->x + rect->width > (uint32_t)state->width)
        rect->width = (uint32_t)state->width - rect->x;
    if (rect->y + rect->height > (uint32_t)state->height)
        rect->height = (uint32_t)state->height - rect->y;
    return 1;
}

int tile_diff_count(const TileState *reference,
                    const uint8_t *captured,
                    TileRect *rects, int max_rects,
                    uint64_t *changed_pixels) {
    int count = 0;
    uint64_t pixels = 0;
    if (!reference || !reference->pixels || !captured) return -1;
    if (max_rects < 0) return -1;
    for (int index = 0; index < reference->tile_count; index++) {
        TileRect rect;
        size_t row_bytes;
        int different = 0;
        if (!tile_rect_for_index(reference, index, &rect)) return -1;
        row_bytes = (size_t)rect.width * 4;
        for (uint32_t y = 0; y < rect.height; y++) {
            size_t offset = ((size_t)(rect.y + y) * (size_t)reference->width +
                             rect.x) * 4;
            if (memcmp(reference->pixels + offset, captured + offset,
                       row_bytes) != 0) {
                different = 1;
                break;
            }
        }
        if (!different) continue;
        pixels += (uint64_t)rect.width * rect.height;
        if (rects == NULL) {
            /* Count-only pass: no rectangle storage, no bound. */
            count++;
            continue;
        }
        if (count >= max_rects) return -1;
        rects[count++] = rect;
    }
    if (changed_pixels) *changed_pixels = pixels;
    return count;
}

void tile_gather_pixels(const uint8_t *pixels, int fb_width,
                        const TileRect *rect, uint8_t *out) {
    if (!pixels || !rect || !out || fb_width <= 0) return;
    for (uint32_t y = 0; y < rect->height; y++) {
        memcpy(out + (size_t)y * rect->width * 4,
               pixels + ((size_t)(rect->y + y) * (size_t)fb_width +
                         rect->x) * 4,
               (size_t)rect->width * 4);
    }
}
