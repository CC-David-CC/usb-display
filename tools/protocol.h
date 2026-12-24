#ifndef USB_DISPLAY_PROTOCOL_H
#define USB_DISPLAY_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define FRAME_MAGIC 0x55444931U /* "UDI1" */
#define FRAME_VERSION 2U
#define FRAME_HEADER_SIZE 128U
#define FRAME_FORMAT_BGRA8888 1U

/* Message types (protocol v2). */
#define FRAME_MSG_RECT_UPDATE 1U
#define FRAME_MSG_TX_END 2U

#define FRAME_FLAG_FULL_FRAME 1ULL

/* All header integers are big-endian. Rectangle payloads are tightly packed
 * BGRA8888 (B,G,R,A per pixel, alpha=255), with no row padding.
 *
 * E1.1 transaction model:
 *  - One capture that produces changes is transmitted as ONE transaction:
 *    N rectangle updates followed by exactly one TX_END marker.
 *  - Full-frame synchronization is a transaction containing a single
 *    rectangle flagged FULL_FRAME. The E0 baseline (--mode full) is the
 *    same mechanism: every capture is such a transaction.
 *  - Unchanged captures transmit nothing (no rectangles, no TX_END).
 *  - The receiver presents a transaction only when its TX_END arrives and
 *    verifies completeness. Incomplete transactions are never presented and
 *    are discarded on disconnect; reconnect requires full-frame resync.
 *
 * Header layout (128 bytes):
 *   0   u32 magic
 *   4   u32 version
 *   8   u32 header_size
 *   12  u32 format
 *   16  u32 message_type (1=RECT_UPDATE, 2=TX_END)
 *   20  u32 reserved (0)
 *   24  u64 flags (bit0 = FULL_FRAME rectangle)
 *   32  u64 transaction_id (strictly increasing per connection)
 *   40  u64 sequence (strictly increasing per message)
 *   48  u64 capture_realtime_ns
 *   56  u64 capture_monotonic_ns
 *   64  u64 capture_ns
 *   72  u64 convert_ns
 *   80  u32 rectangle_count (rectangles in this transaction)
 *   84  u32 rectangle_index (position of this rectangle; TX_END: count)
 *   88  i32 x
 *   92  i32 y
 *   96  u32 width
 *   100 u32 height
 *   104 u32 frame_width
 *   108 u32 frame_height
 *   112 u64 payload_bytes
 *   120 u64 reserved (0)
 */
typedef struct {
    uint32_t message_type;
    uint64_t flags;
    uint64_t transaction_id;
    uint64_t sequence;
    uint64_t capture_realtime_ns;
    uint64_t capture_monotonic_ns;
    uint64_t capture_ns;
    uint64_t convert_ns;
    uint32_t rectangle_count;
    uint32_t rectangle_index;
    int32_t x, y;
    uint32_t width, height;
    uint32_t frame_width, frame_height;
    size_t payload_bytes;
    const uint8_t *payload;
} FrameUpdate;

#endif
