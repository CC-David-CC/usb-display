#ifndef USB_DISPLAY_PROTOCOL_H
#define USB_DISPLAY_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define FRAME_MAGIC 0x55444931U /* "UDI1" */
#define FRAME_VERSION 1U
#define FRAME_HEADER_SIZE 96U
#define FRAME_FORMAT_BGRA8888 1U
#define FRAME_FLAG_FULL_FRAME 1ULL

/* All integer fields in the wire header are big-endian.  The payload is
 * tightly packed BGRA8888 rows, with no row padding.  Rectangle coordinates
 * are relative to the persistent virtual-monitor framebuffer. */
typedef struct {
    uint64_t sequence;
    int32_t x, y;
    uint32_t width, height;
    uint32_t frame_width, frame_height;
    uint32_t format;
    const uint8_t *payload;
    size_t payload_bytes;
    uint64_t capture_realtime_ns;
    uint64_t capture_monotonic_ns;
    uint64_t capture_ns;
    uint64_t convert_ns;
    uint64_t flags;
} FrameUpdate;

#endif
