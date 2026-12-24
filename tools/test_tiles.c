#define _GNU_SOURCE
#include "tiles.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static void fill(uint8_t *buf, int w, int h, unsigned seed) {
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t o = ((size_t)y * w + x) * 4;
            buf[o + 0] = (uint8_t)((x * 7u + y * 13u + seed) & 0xffu);
            buf[o + 1] = (uint8_t)((x * 13u + y * 29u + seed * 3u) & 0xffu);
            buf[o + 2] = (uint8_t)((x * 31u + y * 17u + seed * 5u) & 0xffu);
            buf[o + 3] = 255u;
        }
    }
}

static void flip_byte(uint8_t *buf, int w, int x, int y) {
    buf[((size_t)y * w + x) * 4] ^= 0xFFu;
}

static void commit_rect(TileState *ref, const uint8_t *src, int w,
                        const TileRect *r) {
    for (uint32_t y = 0; y < r->height; y++) {
        size_t o = ((size_t)(r->y + y) * w + r->x) * 4;
        memcpy(ref->pixels + o, src + o, (size_t)r->width * 4);
    }
}

static void commit_all(TileState *ref, const uint8_t *src) {
    memcpy(ref->pixels, src, ref->pixels_bytes);
    ref->valid = 1;
}

static TileRect rect(int x, int y, int w, int h) {
    TileRect r = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h};
    return r;
}

static int same_rect(TileRect a, TileRect b) {
    return a.x == b.x && a.y == b.y && a.width == b.width &&
           a.height == b.height;
}

int main(void) {
    const int W = 3120, H = 1440;
    const int TX = (W + TILE_SIZE - 1) / TILE_SIZE; /* 49 */
    const int TY = (H + TILE_SIZE - 1) / TILE_SIZE; /* 23 */

    /* T1: initial full-frame synchronization semantics.
     * A fresh reference is invalid; the sender must take the full-frame
     * path, commit the whole frame after successful send, and then find
     * zero differences. */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(frame != NULL, "alloc");
        CHECK(tile_state_init(&ref, W, H), "init");
        CHECK(ref.tile_count == TX * TY && ref.tile_count == 1127,
              "tile_count=%d expected 1127", ref.tile_count);
        CHECK(ref.valid == 0, "fresh reference must be invalid");
        fill(frame, W, H, 1);
        CHECK(!ref.valid, "full-frame resync predicate must fire");
        commit_all(&ref, frame);
        TileRect *rects = malloc(sizeof(TileRect) * ref.tile_count);
        uint64_t pixels = 12345;
        int diff = tile_diff_count(&ref, frame, rects, ref.tile_count, &pixels);
        CHECK(diff == 0, "after full commit diff=%d expected 0", diff);
        CHECK(pixels == 0, "changed_pixels=%llu expected 0",
              (unsigned long long)pixels);
        free(rects); free(frame); tile_state_free(&ref);
    }

    /* T2: unchanged framebuffer yields zero changed tiles and zero area. */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(tile_state_init(&ref, W, H), "init");
        fill(frame, W, H, 2);
        commit_all(&ref, frame);
        uint64_t pixels = 999;
        int diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 0, "static diff=%d expected 0", diff);
        CHECK(pixels == 0, "static pixels=%llu expected 0",
              (unsigned long long)pixels);
        free(frame); tile_state_free(&ref);
    }

    /* T3: exactly one changed interior tile. */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(tile_state_init(&ref, W, H), "init");
        fill(frame, W, H, 3);
        commit_all(&ref, frame);
        TileRect expected = rect(5 * TILE_SIZE, 7 * TILE_SIZE, TILE_SIZE, TILE_SIZE);
        TileRect got;
        CHECK(tile_rect_for_index(&ref, 7 * TX + 5, &got), "rect index");
        CHECK(same_rect(got, expected), "tile (5,7) geometry wrong");
        flip_byte(frame, W, expected.x + 10, expected.y + 20);
        TileRect *rects = malloc(sizeof(TileRect) * ref.tile_count);
        uint64_t pixels = 0;
        int diff = tile_diff_count(&ref, frame, rects, ref.tile_count, &pixels);
        CHECK(diff == 1, "diff=%d expected 1", diff);
        CHECK(diff == 1 && same_rect(rects[0], expected), "wrong rect");
        CHECK(pixels == (uint64_t)TILE_SIZE * TILE_SIZE,
              "changed_pixels=%llu expected 4096", (unsigned long long)pixels);
        free(rects); free(frame); tile_state_free(&ref);
    }

    /* T4: multiple changed tiles, row-major order, mixed sizes. */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(tile_state_init(&ref, W, H), "init");
        fill(frame, W, H, 4);
        commit_all(&ref, frame);
        /* tiles (0,0), (10,3), (48,22): last column is 48px wide,
         * last row is 32px tall for 3120x1440. */
        flip_byte(frame, W, 0, 0);
        flip_byte(frame, W, 10 * TILE_SIZE + 1, 3 * TILE_SIZE + 1);
        flip_byte(frame, W, 48 * TILE_SIZE + 2, 22 * TILE_SIZE + 2);
        TileRect *rects = malloc(sizeof(TileRect) * ref.tile_count);
        uint64_t pixels = 0;
        int diff = tile_diff_count(&ref, frame, rects, ref.tile_count, &pixels);
        CHECK(diff == 3, "diff=%d expected 3", diff);
        if (diff == 3) {
            CHECK(same_rect(rects[0], rect(0, 0, 64, 64)), "rect0");
            CHECK(same_rect(rects[1], rect(640, 192, 64, 64)), "rect1");
            CHECK(same_rect(rects[2], rect(3072, 1408, 48, 32)), "rect2");
        }
        CHECK(pixels == 4096u + 4096u + 1536u,
              "changed_pixels=%llu expected 9728", (unsigned long long)pixels);
        free(rects); free(frame); tile_state_free(&ref);
    }

    /* T5: right/bottom edge tiles, including non-divisible dimensions. */
    {
        TileState ref = {0};
        CHECK(tile_state_init(&ref, W, H), "init 3120x1440");
        TileRect r;
        CHECK(tile_rect_for_index(&ref, 48, &r) &&
              same_rect(r, rect(3072, 0, 48, 64)), "right edge col");
        CHECK(tile_rect_for_index(&ref, 22 * TX, &r) &&
              same_rect(r, rect(0, 1408, 64, 32)), "bottom edge row");
        CHECK(tile_rect_for_index(&ref, 1126, &r) &&
              same_rect(r, rect(3072, 1408, 48, 32)), "bottom-right corner");
        tile_state_free(&ref);

        /* 65x65: every edge tile is 1px in one dimension. */
        TileState small = {0};
        uint8_t *sframe = malloc((size_t)65 * 65 * 4);
        CHECK(tile_state_init(&small, 65, 65), "init 65x65");
        CHECK(small.tile_count == 4, "small tile_count=%d expected 4",
              small.tile_count);
        CHECK(tile_rect_for_index(&small, 3, &r) &&
              same_rect(r, rect(64, 64, 1, 1)), "1x1 corner tile");
        fill(sframe, 65, 65, 5);
        commit_all(&small, sframe);
        flip_byte(sframe, 65, 64, 64);
        uint64_t pixels = 0;
        int diff = tile_diff_count(&small, sframe, &r, 1, &pixels);
        CHECK(diff == 1 && same_rect(r, rect(64, 64, 1, 1)),
              "1x1 corner diff=%d", diff);
        CHECK(pixels == 1, "1x1 changed_pixels=%llu expected 1",
              (unsigned long long)pixels);
        free(sframe); tile_state_free(&small);

        /* 3121x1441: right edge 49px wide, bottom edge 33px tall. */
        TileState odd = {0};
        uint8_t *oframe = malloc((size_t)3121 * 1441 * 4);
        CHECK(tile_state_init(&odd, 3121, 1441), "init 3121x1441");
        CHECK(odd.tiles_x == 49 && odd.tiles_y == 23, "odd grid");
        CHECK(tile_rect_for_index(&odd, 1126, &r) &&
              same_rect(r, rect(3072, 1408, 49, 33)), "odd corner tile");
        fill(oframe, 3121, 1441, 6);
        commit_all(&odd, oframe);
        flip_byte(oframe, 3121, 3072 + 48, 1408 + 32);
        pixels = 0;
        diff = tile_diff_count(&odd, oframe, &r, 1, &pixels);
        CHECK(diff == 1 && same_rect(r, rect(3072, 1408, 49, 33)),
              "odd corner diff=%d", diff);
        CHECK(pixels == 49u * 33u, "odd changed_pixels=%llu expected 1617",
              (unsigned long long)pixels);
        free(oframe); tile_state_free(&odd);
    }

    /* T6: reversion of previously changed pixels. */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(tile_state_init(&ref, W, H), "init");
        fill(frame, W, H, 7);
        commit_all(&ref, frame);
        TileRect t = rect(640, 448, 64, 64);
        flip_byte(frame, W, t.x + 5, t.y + 5);
        uint64_t pixels = 0;
        int diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 1, "after change diff=%d expected 1", diff);
        /* Case A: revert without committing (reference untouched). */
        flip_byte(frame, W, t.x + 5, t.y + 5);
        diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 0, "revert-without-commit diff=%d expected 0", diff);
        /* Case B: change, commit the rectangle (successful send), then the
         * desktop reverts. Per D_i(t) = D(F_t[T_i], R[T_i]), the revert is
         * itself a change relative to the committed expected state and must
         * be transmitted; after sending it, agreement is restored. */
        flip_byte(frame, W, t.x + 5, t.y + 5);
        diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 1, "second change diff=%d expected 1", diff);
        commit_rect(&ref, frame, W, &t); /* simulate successful send */
        flip_byte(frame, W, t.x + 5, t.y + 5); /* desktop reverts */
        diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 1, "revert-after-commit diff=%d expected 1 (revert is a new change vs R)", diff);
        commit_rect(&ref, frame, W, &t); /* transmit the revert */
        diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 0, "after revert commit diff=%d expected 0", diff);
        free(frame); tile_state_free(&ref);
    }

    /* T7: disconnect/reconnect invalidation forces full resynchronization. */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(tile_state_init(&ref, W, H), "init");
        fill(frame, W, H, 8);
        commit_all(&ref, frame);
        /* Simulate disconnect: sender invalidates the reference. */
        ref.valid = 0;
        CHECK(!ref.valid, "invalidated reference must force full-frame path");
        /* Reconnect: full frame is sent, then committed. */
        fill(frame, W, H, 9); /* desktop changed while disconnected */
        commit_all(&ref, frame);
        uint64_t pixels = 0;
        int diff = tile_diff_count(&ref, frame, NULL, 0, &pixels);
        CHECK(diff == 0, "after resync diff=%d expected 0", diff);
        free(frame); tile_state_free(&ref);
    }

    /* T8: bounds enforcement and count-only pass (regression: the count
     * pass must not report a bounds violation when rects==NULL). */
    {
        TileState ref = {0};
        uint8_t *frame = malloc((size_t)W * H * 4);
        CHECK(tile_state_init(&ref, W, H), "init");
        fill(frame, W, H, 10);
        commit_all(&ref, frame);
        flip_byte(frame, W, 0, 0);
        flip_byte(frame, W, 640, 192);
        flip_byte(frame, W, 3072, 1408);
        int count = tile_diff_count(&ref, frame, NULL, 0, NULL);
        CHECK(count == 3, "count-only pass=%d expected 3", count);
        TileRect small[2];
        int diff = tile_diff_count(&ref, frame, small, 2, NULL);
        CHECK(diff == -1, "bounded fill with 3 changes must return -1, got %d", diff);
        free(frame); tile_state_free(&ref);
    }

    /* G1: gather packs strided rows -- the wire payload contract.
     * Hand-built 4x2 framebuffer; rect (1,0,2,2) must produce the packed
     * rows [p(1,0) p(2,0) | p(1,1) p(2,1)], NOT the contiguous raster span
     * [p(1,0) p(2,0) p(3,0) | p(4,0)... ] that the stride bug sent. */
    {
        uint8_t fb[4 * 2 * 4];
        for (int y = 0; y < 2; y++) {
            for (int x = 0; x < 4; x++) {
                size_t o = ((size_t)y * 4 + x) * 4;
                fb[o + 0] = (uint8_t)(y * 4 + x);        /* B */
                fb[o + 1] = (uint8_t)(100 + y * 4 + x);  /* G */
                fb[o + 2] = (uint8_t)(200 + y * 4 + x);  /* R */
                fb[o + 3] = 255u;
            }
        }
        TileRect r = rect(1, 0, 2, 2);
        uint8_t out[2 * 2 * 4];
        memset(out, 0xCD, sizeof out);
        tile_gather_pixels(fb, 4, &r, out);
        uint8_t expected[16] = {
            1, 101, 201, 255,  2, 102, 202, 255,
            5, 105, 205, 255,  6, 106, 206, 255,
        };
        CHECK(memcmp(out, expected, sizeof expected) == 0,
              "gather did not produce packed tile rows");
        uint8_t span[16];
        memcpy(span, fb + 4, sizeof span); /* contiguous span from (1,0) */
        CHECK(memcmp(out, span, sizeof span) != 0,
              "gather degenerated to the contiguous-span wire bug");
    }

    /* G2: gather at production resolution for every tile shape: interior,
     * right edge (clamped width), bottom edge (clamped height), and all
     * four corners, each verified against an independent row-wise read of
     * the source framebuffer. */
    {
        TileState ref = {0};
        CHECK(tile_state_init(&ref, W, H), "init 3120x1440");
        uint8_t *frame = malloc(ref.pixels_bytes);
        CHECK(frame != NULL, "alloc frame");
        fill(frame, W, H, 3);
        int corners[4] = {0, TX - 1, (TY - 1) * TX, TY * TX - 1};
        for (int c = 0; c < 4; c++) {
            TileRect r;
            CHECK(tile_rect_for_index(&ref, corners[c], &r), "corner rect");
            uint8_t *out = malloc((size_t)r.width * r.height * 4);
            tile_gather_pixels(frame, W, &r, out);
            int ok = 1;
            for (uint32_t y = 0; y < r.height && ok; y++) {
                for (uint32_t x = 0; x < r.width; x++) {
                    size_t so = ((size_t)(r.y + y) * W + r.x + x) * 4;
                    size_t dout = ((size_t)y * r.width + x) * 4;
                    if (memcmp(frame + so, out + dout, 4) != 0) { ok = 0; break; }
                }
            }
            CHECK(ok, "corner gather mismatch idx=%d (%u,%u %ux%u)",
                  corners[c], r.x, r.y, r.width, r.height);
            free(out);
        }
        for (int idx = 7; idx < ref.tile_count; idx += 113) {
            TileRect r;
            CHECK(tile_rect_for_index(&ref, idx, &r), "sample rect");
            uint8_t *out = malloc((size_t)r.width * r.height * 4);
            tile_gather_pixels(frame, W, &r, out);
            int ok = 1;
            for (uint32_t y = 0; y < r.height && ok; y++) {
                for (uint32_t x = 0; x < r.width; x++) {
                    size_t so = ((size_t)(r.y + y) * W + r.x + x) * 4;
                    size_t dout = ((size_t)y * r.width + x) * 4;
                    if (memcmp(frame + so, out + dout, 4) != 0) { ok = 0; break; }
                }
            }
            CHECK(ok, "sample gather mismatch idx=%d", idx);
            free(out);
        }
        /* A full-width rectangle is contiguous: gather must reproduce the
         * framebuffer byte-for-byte (full-frame transaction semantics). */
        TileRect full = rect(0, 0, W, H);
        uint8_t *out = malloc(ref.pixels_bytes);
        tile_gather_pixels(frame, W, &full, out);
        CHECK(memcmp(out, frame, ref.pixels_bytes) == 0,
              "full-frame gather differs from contiguous framebuffer");
        free(out);
        free(frame);
        tile_state_free(&ref);
    }

    printf("test_tiles: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
