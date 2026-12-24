#define _GNU_SOURCE
#include "framebuffer.h"
#include "protocol.h"
#include "preflight.h"
#include "tiles.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* FNV-1a 64-bit hash, identical implementation to the Android receiver's
 * FRAMESYNC logging so host capture generations and receiver reconstruction
 * frames can be compared exactly. */
static uint64_t fnv1a64(const uint8_t *data, size_t len) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

static void put_u32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void put_u64(uint8_t *p, uint64_t value) {
    for (int i = 7; i >= 0; i--) {
        p[i] = (uint8_t)value;
        value >>= 8;
    }
}

/* Diagnostic: write a raw BGRA8888 buffer as a P6 PPM. */
static int write_bgra_ppm(const char *path, const uint8_t *bgra,
                          int width, int height) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", width, height);
    size_t row = (size_t)width * 4;
    uint8_t *rgb = malloc((size_t)width * 3);
    for (int y = 0; y < height; y++) {
        const uint8_t *src = bgra + (size_t)y * row;
        for (int x = 0; x < width; x++) {
            rgb[x * 3 + 0] = src[x * 4 + 2];
            rgb[x * 3 + 1] = src[x * 4 + 1];
            rgb[x * 3 + 2] = src[x * 4 + 0];
        }
        fwrite(rgb, 1, (size_t)width * 3, f);
    }
    free(rgb);
    fclose(f);
    return 0;
}

/* Encode a protocol v2 header. Layout is documented in protocol.h. */
static void encode_header(const FrameUpdate *update, uint8_t header[FRAME_HEADER_SIZE]) {
    memset(header, 0, FRAME_HEADER_SIZE);
    put_u32(header + 0, FRAME_MAGIC);
    put_u32(header + 4, FRAME_VERSION);
    put_u32(header + 8, FRAME_HEADER_SIZE);
    put_u32(header + 12, FRAME_FORMAT_BGRA8888);
    put_u32(header + 16, update->message_type);
    /* header+20 reserved */
    put_u64(header + 24, update->flags);
    put_u64(header + 32, update->transaction_id);
    put_u64(header + 40, update->sequence);
    put_u64(header + 48, update->capture_realtime_ns);
    put_u64(header + 56, update->capture_monotonic_ns);
    put_u64(header + 64, update->capture_ns);
    put_u64(header + 72, update->convert_ns);
    put_u32(header + 80, update->rectangle_count);
    put_u32(header + 84, update->rectangle_index);
    put_u32(header + 88, (uint32_t)update->x);
    put_u32(header + 92, (uint32_t)update->y);
    put_u32(header + 96, update->width);
    put_u32(header + 100, update->height);
    put_u32(header + 104, update->frame_width);
    put_u32(header + 108, update->frame_height);
    put_u64(header + 112, update->payload_bytes);
    /* header+120 reserved */
}

static int send_all(int fd, const uint8_t *data, size_t length) {
    while (length) {
        ssize_t sent = send(fd, data, length, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (sent == 0) return -1;
        data += sent;
        length -= (size_t)sent;
    }
    return 0;
}

static int read_system_cpu(unsigned long long *total, unsigned long long *idle) {
    FILE *file = fopen("/proc/stat", "r");
    if (!file) return -1;
    char line[512];
    if (!fgets(line, sizeof(line), file)) {
        fclose(file);
        return -1;
    }
    fclose(file);
    unsigned long long values[10] = {0};
    int count = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                       &values[0], &values[1], &values[2], &values[3], &values[4],
                       &values[5], &values[6], &values[7], &values[8], &values[9]);
    if (count < 4) return -1;
    *total = 0;
    for (int i = 0; i < 8 && i < count; i++) *total += values[i];
    *idle = values[3] + (count > 4 ? values[4] : 0);
    return 0;
}

static double process_cpu_percent(const struct rusage *before,
                                  const struct rusage *after, double elapsed) {
    double before_us = (before->ru_utime.tv_sec + before->ru_stime.tv_sec) * 1000000.0
                     + before->ru_utime.tv_usec + before->ru_stime.tv_usec;
    double after_us = (after->ru_utime.tv_sec + after->ru_stime.tv_sec) * 1000000.0
                     + after->ru_utime.tv_usec + after->ru_stime.tv_usec;
    return elapsed > 0 ? ((after_us - before_us) / 1000000.0) / elapsed * 100.0 : 0;
}

static double system_cpu_percent(unsigned long long total_before,
                                 unsigned long long idle_before,
                                 unsigned long long total_after,
                                 unsigned long long idle_after) {
    unsigned long long total_delta = total_after - total_before;
    unsigned long long idle_delta = idle_after - idle_before;
    if (!total_delta || idle_delta > total_delta) return 0;
    return (double)(total_delta - idle_delta) / (double)total_delta * 100.0;
}

static double mean(double sum, uint64_t count) {
    return count ? sum / (double)count : 0;
}

static void sleep_until(uint64_t deadline) {
    struct timespec ts = {
        .tv_sec = (time_t)(deadline / 1000000000ULL),
        .tv_nsec = (long)(deadline % 1000000000ULL)
    };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

/* Send one rectangle update message. Returns 0 on success. */
static int send_rect_update(int fd,
                            const Framebuffer *framebuffer,
                            uint64_t *sequence,
                            uint64_t transaction_id,
                            uint32_t rectangle_count,
                            uint32_t rectangle_index,
                            uint64_t flags,
                            uint64_t capture_realtime,
                            uint64_t capture_monotonic,
                            uint64_t capture_ns,
                            uint64_t convert_ns,
                            uint32_t x, uint32_t y,
                            uint32_t width, uint32_t height,
                            const uint8_t *payload,
                            size_t payload_bytes) {
    FrameUpdate update = {
        .message_type = FRAME_MSG_RECT_UPDATE,
        .flags = flags,
        .transaction_id = transaction_id,
        .sequence = ++(*sequence),
        .capture_realtime_ns = capture_realtime,
        .capture_monotonic_ns = capture_monotonic,
        .capture_ns = capture_ns,
        .convert_ns = convert_ns,
        .rectangle_count = rectangle_count,
        .rectangle_index = rectangle_index,
        .x = (int32_t)x, .y = (int32_t)y,
        .width = width, .height = height,
        .frame_width = (uint32_t)framebuffer->width,
        .frame_height = (uint32_t)framebuffer->height,
        .payload = payload,
        .payload_bytes = payload_bytes
    };
    uint8_t header[FRAME_HEADER_SIZE];
    encode_header(&update, header);
    if (send_all(fd, header, FRAME_HEADER_SIZE) != 0) return -1;
    return send_all(fd, payload, payload_bytes);
}

/* Send the transaction completion marker. Returns 0 on success. */
static int send_tx_end(int fd,
                       const Framebuffer *framebuffer,
                       uint64_t *sequence,
                       uint64_t transaction_id,
                       uint32_t rectangle_count,
                       uint64_t capture_realtime,
                       uint64_t capture_monotonic,
                       uint64_t capture_ns,
                       uint64_t convert_ns) {
    FrameUpdate update = {
        .message_type = FRAME_MSG_TX_END,
        .flags = 0,
        .transaction_id = transaction_id,
        .sequence = ++(*sequence),
        .capture_realtime_ns = capture_realtime,
        .capture_monotonic_ns = capture_monotonic,
        .capture_ns = capture_ns,
        .convert_ns = convert_ns,
        .rectangle_count = rectangle_count,
        .rectangle_index = rectangle_count,
        .frame_width = (uint32_t)framebuffer->width,
        .frame_height = (uint32_t)framebuffer->height,
        .payload = NULL,
        .payload_bytes = 0
    };
    uint8_t header[FRAME_HEADER_SIZE];
    encode_header(&update, header);
    return send_all(fd, header, FRAME_HEADER_SIZE);
}

static void usage(const char *program) {
    fprintf(stderr,
            "usage: %s [--port PORT] [--fps FPS] [--seconds SECONDS]\n"
            "           [--frames CAPTURE_PASSES] [--mode full|tiles]\n"
            "  --mode full  E0 baseline: every capture is a full-frame transaction\n"
            "  --mode tiles E1: exact 64x64 dirty-tile transactions vs receiver state\n"
            "  --frames     stop after N capture passes\n",
            program);
}

int main(int argc, char **argv) {
    int port = 37373;
    int requested_fps = 5;
    double requested_seconds = 0;
    uint64_t frame_limit = 0;
    int tile_mode = 0;
    int verify_attempts = 0;
    double resync_seconds = 0;
    int hash_captures = 0;
    const char *dump_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) requested_fps = atoi(argv[++i]);
        else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) requested_seconds = atof(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frame_limit = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *mode = argv[++i];
            if (strcmp(mode, "full") == 0) tile_mode = 0;
            else if (strcmp(mode, "tiles") == 0) tile_mode = 1;
            else { usage(argv[0]); return 2; }
        }
        else if (strcmp(argv[i], "--verify-capture") == 0 && i + 1 < argc) {
            verify_attempts = atoi(argv[++i]);
        }
        else if (strcmp(argv[i], "--resync-seconds") == 0 && i + 1 < argc) {
            resync_seconds = atof(argv[++i]);
        }
        else if (strcmp(argv[i], "--hash-captures") == 0) {
            hash_captures = 1;
        }
        else if (strcmp(argv[i], "--dump-dir") == 0 && i + 1 < argc) {
            dump_dir = argv[++i];
        }
        else if (strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 2; }
    }
    if (port <= 0 || port > 65535 || requested_fps <= 0 || requested_seconds < 0
        || resync_seconds < 0) {
        usage(argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);

    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) { perror("socket"); return 1; }
    int reuse = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) != 0) {
        perror("bind"); close(server); return 1;
    }
    if (listen(server, 1) != 0) { perror("listen"); close(server); return 1; }
    /* Fail closed before capture or transmission. This never loads modules. */
    if (preflight_check() != 0) {
        close(server);
        return 1;
    }
    fprintf(stderr, "listening on 127.0.0.1:%d; ADB reverse must forward device localhost:%d to this port\n",
            port, port);

    Framebuffer framebuffer;
    if (framebuffer_open(&framebuffer, 3240, 0, 3120, 1440) != 0) {
        framebuffer_close(&framebuffer);
        close(server);
        return 1;
    }

    if (verify_attempts > 0 &&
        framebuffer_enable_verify(&framebuffer, verify_attempts) != 0) {
        framebuffer_close(&framebuffer);
        close(server);
        return 1;
    }

    TileState reference = {0};
    if (tile_mode && !tile_state_init(&reference, framebuffer.width, framebuffer.height)) {
        fprintf(stderr, "tile reference allocation failed\n");
        tile_state_free(&reference);
        framebuffer_close(&framebuffer);
        close(server);
        return 1;
    }

    uint64_t start = framebuffer_monotonic_ns();
    uint64_t last_resync_ns = start;
    uint64_t resync_ns = resync_seconds > 0
                       ? (uint64_t)(resync_seconds * 1000000000.0) : 0;
    uint64_t resyncs = 0;
    uint64_t deadline = requested_seconds > 0
                      ? start + (uint64_t)(requested_seconds * 1000000000.0) : UINT64_MAX;
    uint64_t next_frame = start;
    uint64_t interval_ns = 1000000000ULL / (uint64_t)requested_fps;
    uint64_t captures = 0, transactions = 0, rectangles = 0;
    uint64_t bytes = 0, sequence = 0, transaction_id = 0;
    uint64_t changed_tiles_total = 0, changed_pixels_total = 0;
    uint64_t full_transactions = 0, tile_transactions = 0, empty_captures = 0;
    double capture_sum = 0, convert_sum = 0, compare_sum = 0;
    double transmit_sum = 0, total_sum = 0;
    int client = -1;
    unsigned long long system_total_before = 0, system_idle_before = 0;
    unsigned long long system_total_after = 0, system_idle_after = 0;
    struct rusage process_before = {0}, process_after = {0};
    read_system_cpu(&system_total_before, &system_idle_before);
    getrusage(RUSAGE_SELF, &process_before);

    while (framebuffer_monotonic_ns() < deadline &&
           (!frame_limit || captures < frame_limit)) {
        if (client < 0) {
            uint64_t now = framebuffer_monotonic_ns();
            int timeout = -1;
            if (deadline != UINT64_MAX) {
                uint64_t remaining = deadline > now ? deadline - now : 0;
                timeout = remaining > 1000000000ULL ? 1000 : (int)((remaining + 999999) / 1000000);
            }
            struct pollfd pfd = {.fd = server, .events = POLLIN};
            int ready = poll(&pfd, 1, timeout);
            if (ready < 0) {
                if (errno == EINTR) continue;
                perror("poll"); break;
            }
            if (ready == 0) continue;
            client = accept(server, NULL, NULL);
            if (client < 0) {
                if (errno == EINTR) continue;
                perror("accept"); break;
            }
            int no_delay = 1;
            int send_buffer = 4 * 1024 * 1024;
            setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
            setsockopt(client, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
            struct timeval send_timeout = {.tv_sec = 5, .tv_usec = 0};
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
            next_frame = framebuffer_monotonic_ns();
            /* Any new connection invalidates the expected receiver state:
             * the next transaction must be a complete full frame. */
            if (tile_mode) reference.valid = 0;
            fprintf(stderr, "receiver connected; reference invalidated; full-frame transaction required\n");
        }

        /* The protocol is send-only: a readable client socket can only mean
         * the peer closed or errored. Detect silent disconnects so the
         * reference is invalidated and a reconnect can resynchronize. */
        if (client >= 0) {
            struct pollfd cpfd = {.fd = client, .events = POLLIN};
            int pr = poll(&cpfd, 1, 0);
            if (pr < 0 && errno != EINTR) { perror("poll client"); break; }
            if (pr > 0 && (cpfd.revents & (POLLIN | POLLERR | POLLHUP))) {
                fprintf(stderr, "receiver disconnected by peer (revents=0x%x)\n",
                        cpfd.revents);
                close(client);
                client = -1;
                if (tile_mode) reference.valid = 0;
                continue;
            }
        }

        uint64_t frame_start = framebuffer_monotonic_ns();
        if (frame_start >= deadline || (frame_limit && captures >= frame_limit)) break;
        /* Periodic forced full-frame resynchronization: bounds any
         * divergence between the reference and the receiver (including
         * content anomalies in the capture path under repaint load) to one
         * resync period, without waiting for a disconnect. */
        if (resync_ns > 0 && tile_mode && reference.valid &&
            frame_start - last_resync_ns >= resync_ns) {
            reference.valid = 0;
            resyncs++;
        }
        FramebufferTiming timing = {0};
        uint64_t capture_realtime = framebuffer_realtime_ns();
        uint64_t capture_monotonic = framebuffer_monotonic_ns();
        if (framebuffer_capture(&framebuffer, &timing) != 0) {
            fprintf(stderr, "capture failed; stopping sender\n");
            break;
        }
        captures++;
        if (hash_captures) {
            fprintf(stderr, "CAPHASH seq=%llu hash=%016llx\n",
                    (unsigned long long)captures,
                    (unsigned long long)fnv1a64(framebuffer.pixels,
                                                (size_t)framebuffer.width *
                                                framebuffer.height * 4));
        }
        capture_sum += (double)timing.capture_ns / 1000000.0;
        convert_sum += (double)timing.convert_ns / 1000000.0;

        uint64_t transmit_start = framebuffer_monotonic_ns();
        int send_result = 0;
        size_t tx_payload_bytes = 0;
        uint32_t tx_rectangles = 0;

        if (!tile_mode || !reference.valid) {
            /* Full-frame transaction: initialization, reconnect resync, or
             * the E0 baseline (one full-frame rectangle per capture). */
            uint64_t tx = ++transaction_id;
            size_t payload_bytes = (size_t)framebuffer.width * framebuffer.height * 4;
            /* The full frame spans the whole framebuffer, so the packed
             * wire layout and the memory layout coincide; no gather
             * needed here (see the tile path for why it is needed). */
            send_result = send_rect_update(client, &framebuffer, &sequence,
                                           tx, 1, 0, FRAME_FLAG_FULL_FRAME,
                                           capture_realtime, capture_monotonic,
                                           timing.capture_ns, timing.convert_ns,
                                           0, 0,
                                           (uint32_t)framebuffer.width,
                                           (uint32_t)framebuffer.height,
                                           framebuffer.pixels, payload_bytes);
            if (send_result == 0) {
                tx_payload_bytes = payload_bytes;
                tx_rectangles = 1;
                rectangles++;
                /* Commit the reference only after successful transmission. */
                if (tile_mode) {
                    memcpy(reference.pixels, framebuffer.pixels, reference.pixels_bytes);
                    reference.valid = 1;
                    last_resync_ns = framebuffer_monotonic_ns();
                }
                if (hash_captures) {
                    fprintf(stderr,
                            "TX tx=%llu seq=%llu kind=full rects=1 "
                            "hash=%016llx\n",
                            (unsigned long long)tx,
                            (unsigned long long)sequence,
                            (unsigned long long)fnv1a64(
                                framebuffer.pixels,
                                (size_t)framebuffer.width *
                                framebuffer.height * 4));
                }
                send_result = send_tx_end(client, &framebuffer, &sequence,
                                          tx, 1,
                                          capture_realtime, capture_monotonic,
                                          timing.capture_ns, timing.convert_ns);
                if (send_result == 0) {
                    transactions++;
                    full_transactions++;
                    bytes += 2 * FRAME_HEADER_SIZE + payload_bytes;
                    if (dump_dir) {
                        char p[512];
                        snprintf(p, sizeof p, "%s/cap_T%llu.ppm", dump_dir,
                                 (unsigned long long)tx);
                        write_bgra_ppm(p, framebuffer.pixels,
                                       framebuffer.width, framebuffer.height);
                        snprintf(p, sizeof p, "%s/ref_T%llu.ppm", dump_dir,
                                 (unsigned long long)tx);
                        write_bgra_ppm(p, reference.pixels,
                                       framebuffer.width, framebuffer.height);
                    }
                    if (hash_captures) {
                        fprintf(stderr,
                                "REFHASH tx=%llu kind=full hash=%016llx\n",
                                (unsigned long long)tx,
                                (unsigned long long)fnv1a64(
                                    reference.pixels,
                                    (size_t)reference.width *
                                    reference.height * 4));
                    }
                }
            }
        } else {
            /* Exact comparison against the receiver's expected state. */
            uint64_t compare_start = framebuffer_monotonic_ns();
            TileRect *rects = malloc(sizeof(TileRect) * (size_t)reference.tile_count);
            uint64_t *rect_hashes = hash_captures
                ? malloc(sizeof(uint64_t) * (size_t)reference.tile_count) : NULL;
            TileRect *sent_rects = hash_captures
                ? malloc(sizeof(TileRect) * (size_t)reference.tile_count) : NULL;
            if (!rects || (hash_captures && (!rect_hashes || !sent_rects))) {
                fprintf(stderr, "tile rectangle allocation failed\n");
                free(rects);
                free(rect_hashes);
                free(sent_rects);
                break;
            }
            uint64_t changed_pixels = 0;
            int diff = tile_diff_count(&reference, framebuffer.pixels,
                                       rects, reference.tile_count,
                                       &changed_pixels);
            compare_sum += (double)(framebuffer_monotonic_ns() - compare_start) / 1000000.0;
            if (diff < 0) {
                free(rects);
                fprintf(stderr, "tile diff exceeded bounds; stopping sender\n");
                break;
            }
            if (diff == 0) {
                /* Unchanged capture: transmit nothing, not even TX_END. */
                empty_captures++;
            } else {
                uint64_t tx = ++transaction_id;
                int sent_tiles = 0;
                /* The wire payload is tightly packed rows (protocol.h).
                 * A rectangle inside the framebuffer is strided (row
                 * stride = framebuffer.width * 4), so gather each tile
                 * into a reusable packed buffer before sending. Passing
                 * framebuffer.pixels + offset with length width*height*4
                 * would put a contiguous raster span on the wire --
                 * bleeding across framebuffer rows instead of the tile --
                 * which corrupted every incremental update on the phone
                 * while full-frame transactions (width == framebuffer
                 * width, trivially contiguous) stayed correct. */
                size_t max_rect_bytes = 0;
                for (int r = 0; r < diff; r++) {
                    size_t rb = (size_t)rects[r].width * rects[r].height * 4;
                    if (rb > max_rect_bytes) max_rect_bytes = rb;
                }
                uint8_t *tile_buf = malloc(max_rect_bytes);
                if (!tile_buf) {
                    /* Nothing has been sent yet: skip this capture, keep
                     * the reference valid, and retry on the next frame. */
                    fprintf(stderr, "tile payload allocation failed; "
                                    "skipping capture\n");
                    free(rects);
                    free(rect_hashes);
                    free(sent_rects);
                    continue;
                }
                for (int r = 0; r < diff; r++) {
                    const TileRect *rect = &rects[r];
                    size_t rect_bytes = (size_t)rect->width * rect->height * 4;
                    tile_gather_pixels(framebuffer.pixels, framebuffer.width,
                                       rect, tile_buf);
                    send_result = send_rect_update(client, &framebuffer, &sequence,
                                                   tx, (uint32_t)diff, (uint32_t)r,
                                                   0,
                                                   capture_realtime, capture_monotonic,
                                                   timing.capture_ns, timing.convert_ns,
                                                   rect->x, rect->y,
                                                   rect->width, rect->height,
                                                   tile_buf,
                                                   rect_bytes);
                    if (hash_captures && rect_bytes <= 4096 * 4096) {
                        uint64_t ph = fnv1a64(tile_buf, rect_bytes);
                        fprintf(stderr,
                                "RECT tx=%llu i=%d x=%u y=%u w=%u h=%u "
                                "phash=%016llx\n",
                                (unsigned long long)tx, r, rect->x, rect->y,
                                rect->width, rect->height,
                                (unsigned long long)ph);
                        rect_hashes[sent_tiles] = ph;
                        sent_rects[sent_tiles] = *rect;
                    }
                    if (send_result != 0) break;
                    /* Ordered TCP success: the receiver's expected state now
                     * contains this exact rectangle. */
                    for (uint32_t y = 0; y < rect->height; y++) {
                        size_t row_offset = ((size_t)(rect->y + y) * framebuffer.width +
                                             rect->x) * 4;
                        memcpy(reference.pixels + row_offset,
                               framebuffer.pixels + row_offset,
                               (size_t)rect->width * 4);
                    }
                    sent_tiles++;
                    rectangles++;
                    tx_payload_bytes += rect_bytes;
                }
                if (hash_captures && rect_hashes) {
                    for (int r = 0; r < sent_tiles; r++) {
                        const TileRect *sr = &sent_rects[r];
                        size_t rb = (size_t)sr->width * sr->height * 4;
                        tile_gather_pixels(framebuffer.pixels,
                                           framebuffer.width, sr, tile_buf);
                        uint64_t now_h = fnv1a64(tile_buf, rb);
                        if (now_h != rect_hashes[r]) {
                            fprintf(stderr,
                                    "RECT2 tx=%llu i=%d CHANGED send=%016llx "
                                    "post=%016llx\n",
                                    (unsigned long long)tx, r,
                                    (unsigned long long)rect_hashes[r],
                                    (unsigned long long)now_h);
                        }
                    }
                }
                changed_tiles_total += (uint64_t)diff;
                changed_pixels_total += changed_pixels;
                if (hash_captures) {
                    fprintf(stderr,
                            "TX tx=%llu seq=%llu kind=tiles rects=%d "
                            "hash=%016llx\n",
                            (unsigned long long)tx,
                            (unsigned long long)sequence,
                            sent_tiles,
                            (unsigned long long)fnv1a64(
                                framebuffer.pixels,
                                (size_t)framebuffer.width *
                                framebuffer.height * 4));
                }
                if (send_result == 0) {
                    /* Transaction completion marker: the receiver may now
                     * present the transaction atomically. */
                    send_result = send_tx_end(client, &framebuffer, &sequence,
                                              tx, (uint32_t)diff,
                                              capture_realtime, capture_monotonic,
                                              timing.capture_ns, timing.convert_ns);
                }
                if (send_result == 0) {
                    tx_rectangles = (uint32_t)sent_tiles;
                    transactions++;
                    tile_transactions++;
                    bytes += (uint64_t)sent_tiles * FRAME_HEADER_SIZE
                           + FRAME_HEADER_SIZE + tx_payload_bytes;
                    if (dump_dir) {
                        char p[512];
                        snprintf(p, sizeof p, "%s/cap_T%llu.ppm", dump_dir,
                                 (unsigned long long)tx);
                        write_bgra_ppm(p, framebuffer.pixels,
                                       framebuffer.width, framebuffer.height);
                        snprintf(p, sizeof p, "%s/ref_T%llu.ppm", dump_dir,
                                 (unsigned long long)tx);
                        write_bgra_ppm(p, reference.pixels,
                                       framebuffer.width, framebuffer.height);
                    }
                    if (hash_captures) {
                        fprintf(stderr,
                                "REFHASH tx=%llu kind=tiles rects=%d "
                                "hash=%016llx\n",
                                (unsigned long long)tx, sent_tiles,
                                (unsigned long long)fnv1a64(
                                    reference.pixels,
                                    (size_t)reference.width *
                                    reference.height * 4));
                    }
                }
                free(tile_buf);
            }
            free(rects);
            free(rect_hashes);
            free(sent_rects);
        }

        uint64_t transmit_end = framebuffer_monotonic_ns();
        if (send_result != 0) {
            fprintf(stderr, "receiver disconnected or transmission failed: %s\n",
                    strerror(errno));
            close(client);
            client = -1;
            if (tile_mode) reference.valid = 0;
            continue;
        }
        uint64_t frame_end = framebuffer_monotonic_ns();
        double transmit_ms = (double)(transmit_end - transmit_start) / 1000000.0;
        double total_ms = (double)(frame_end - frame_start) / 1000000.0;
        transmit_sum += transmit_ms;
        total_sum += total_ms;
        if (!tile_mode && (transactions == 1 || transactions % 10 == 0)) {
            fprintf(stderr,
                    "transaction=%llu rectangles=%u capture_ms=%.3f convert_ms=%.3f transmit_ms=%.3f total_ms=%.3f bytes=%zu\n",
                    (unsigned long long)transactions, tx_rectangles,
                    (double)timing.capture_ns / 1000000.0,
                    (double)timing.convert_ns / 1000000.0,
                    transmit_ms, total_ms, tx_payload_bytes);
        }
        if (tile_mode && (captures == 1 || captures % 30 == 0)) {
            fprintf(stderr,
                    "capture=%llu transactions=%llu rectangles=%llu changed_tiles=%llu changed_pixels=%llu bytes=%llu empty=%llu compare_ms=%.3f capture_ms=%.3f transmit_ms=%.3f\n",
                    (unsigned long long)captures,
                    (unsigned long long)transactions,
                    (unsigned long long)rectangles,
                    (unsigned long long)changed_tiles_total,
                    (unsigned long long)changed_pixels_total,
                    (unsigned long long)bytes,
                    (unsigned long long)empty_captures,
                    compare_sum / (double)captures,
                    (double)timing.capture_ns / 1000000.0,
                    transmit_ms);
        }
        next_frame += interval_ns;
        uint64_t now = framebuffer_monotonic_ns();
        if (next_frame <= now) next_frame = now;
        else sleep_until(next_frame);
    }

    uint64_t end = framebuffer_monotonic_ns();
    read_system_cpu(&system_total_after, &system_idle_after);
    getrusage(RUSAGE_SELF, &process_after);
    if (client >= 0) close(client);
    close(server);
    tile_state_free(&reference);
    double elapsed = (double)(end - start) / 1000000000.0;
    double achieved_capture_fps = elapsed > 0 ? (double)captures / elapsed : 0;
    double achieved_transaction_fps = elapsed > 0 ? (double)transactions / elapsed : 0;
    double rectangle_rate = elapsed > 0 ? (double)rectangles / elapsed : 0;
    double throughput_mbps = elapsed > 0 ? (double)bytes * 8.0 / elapsed / 1000000.0 : 0;
    printf("{\n");
    printf("  \"region\": {\"x\": 3240, \"y\": 0, \"width\": 3120, \"height\": 1440},\n");
    printf("  \"requested_fps\": %d,\n", requested_fps);
    printf("  \"duration_seconds\": %.6f,\n", elapsed);
    printf("  \"protocol_version\": %u,\n", FRAME_VERSION);
    printf("  \"mode\": \"%s\",\n", tile_mode ? "exact-64x64-tile-transactions" : "full-frame-transactions");
    printf("  \"tile_size\": %d,\n", TILE_SIZE);
    printf("  \"captures\": %llu,\n", (unsigned long long)captures);
    printf("  \"achieved_capture_fps\": %.6f,\n", achieved_capture_fps);
    printf("  \"transactions\": %llu,\n", (unsigned long long)transactions);
    printf("  \"achieved_transaction_fps\": %.6f,\n", achieved_transaction_fps);
    printf("  \"rectangles_sent\": %llu,\n", (unsigned long long)rectangles);
    printf("  \"rectangle_rate\": %.6f,\n", rectangle_rate);
    printf("  \"full_transactions\": %llu,\n", (unsigned long long)full_transactions);
    printf("  \"tile_transactions\": %llu,\n", (unsigned long long)tile_transactions);
    printf("  \"empty_captures\": %llu,\n", (unsigned long long)empty_captures);
    printf("  \"changed_tiles_total\": %llu,\n", (unsigned long long)changed_tiles_total);
    printf("  \"changed_pixels_total\": %llu,\n", (unsigned long long)changed_pixels_total);
    printf("  \"bytes_sent\": %llu,\n", (unsigned long long)bytes);
    printf("  \"throughput_mbps\": %.6f,\n", throughput_mbps);
    printf("  \"capture_ms_mean\": %.6f,\n", mean(capture_sum, captures));
    printf("  \"convert_ms_mean\": %.6f,\n", mean(convert_sum, captures));
    printf("  \"compare_ms_mean\": %.6f,\n", mean(compare_sum, captures));
    printf("  \"transmit_ms_mean\": %.6f,\n", mean(transmit_sum, captures));
    printf("  \"total_frame_ms_mean\": %.6f,\n", mean(total_sum, captures));
    printf("  \"process_cpu_percent\": %.6f,\n",
           process_cpu_percent(&process_before, &process_after, elapsed));
    printf("  \"system_cpu_percent\": %.6f,\n",
           system_cpu_percent(system_total_before, system_idle_before,
                              system_total_after, system_idle_after));
    printf("  \"resync_seconds\": %.6f,\n", resync_seconds);
    printf("  \"resyncs\": %llu,\n", (unsigned long long)resyncs);
    printf("  \"verify_attempts\": %d,\n", verify_attempts);
    printf("  \"verify_retries_total\": %llu,\n",
           (unsigned long long)framebuffer.verify_retries_total);
    printf("  \"encoding\": \"none (raw BGRA8888)\",\n");
    printf("  \"transport\": \"ADB reverse TCP; %s\"\n",
           tile_mode ? "atomic exact dirty-tile transactions" : "atomic full-frame transactions");
    printf("}\n");
    framebuffer_close(&framebuffer);
    return captures ? 0 : 1;
}
