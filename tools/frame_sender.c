#define _GNU_SOURCE
#include "framebuffer.h"
#include "protocol.h"
#include "preflight.h"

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

static void encode_header(const FrameUpdate *update, uint8_t header[FRAME_HEADER_SIZE]) {
    memset(header, 0, FRAME_HEADER_SIZE);
    put_u32(header + 0, FRAME_MAGIC);
    put_u32(header + 4, FRAME_VERSION);
    put_u32(header + 8, FRAME_HEADER_SIZE);
    put_u32(header + 12, update->format);
    put_u64(header + 16, update->flags);
    put_u64(header + 24, update->sequence);
    put_u64(header + 32, update->capture_realtime_ns);
    put_u64(header + 40, update->capture_monotonic_ns);
    put_u64(header + 48, update->capture_ns);
    put_u64(header + 56, update->convert_ns);
    put_u32(header + 64, (uint32_t)update->x);
    put_u32(header + 68, (uint32_t)update->y);
    put_u32(header + 72, update->width);
    put_u32(header + 76, update->height);
    put_u32(header + 80, update->frame_width);
    put_u32(header + 84, update->frame_height);
    put_u64(header + 88, update->payload_bytes);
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

static void usage(const char *program) {
    fprintf(stderr,
            "usage: %s [--port PORT] [--fps FPS] [--seconds SECONDS] [--frames COUNT]\n",
            program);
}

int main(int argc, char **argv) {
    int port = 37373;
    int requested_fps = 5;
    double requested_seconds = 0;
    uint64_t frame_limit = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) requested_fps = atoi(argv[++i]);
        else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) requested_seconds = atof(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) frame_limit = strtoull(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 2; }
    }
    if (port <= 0 || port > 65535 || requested_fps <= 0 || requested_seconds < 0) {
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

    uint64_t start = framebuffer_monotonic_ns();
    uint64_t deadline = requested_seconds > 0
                      ? start + (uint64_t)(requested_seconds * 1000000000.0) : UINT64_MAX;
    uint64_t next_frame = start;
    uint64_t interval_ns = 1000000000ULL / (uint64_t)requested_fps;
    uint64_t frames = 0, bytes = 0, sequence = 0;
    double capture_sum = 0, convert_sum = 0, transmit_sum = 0, total_sum = 0;
    int client = -1;
    unsigned long long system_total_before = 0, system_idle_before = 0;
    unsigned long long system_total_after = 0, system_idle_after = 0;
    struct rusage process_before = {0}, process_after = {0};
    read_system_cpu(&system_total_before, &system_idle_before);
    getrusage(RUSAGE_SELF, &process_before);

    while (framebuffer_monotonic_ns() < deadline &&
           (!frame_limit || frames < frame_limit)) {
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
            fprintf(stderr, "receiver connected\n");
        }

        uint64_t frame_start = framebuffer_monotonic_ns();
        if (frame_start >= deadline || (frame_limit && frames >= frame_limit)) break;
        FramebufferTiming timing = {0};
        uint64_t capture_realtime = framebuffer_realtime_ns();
        uint64_t capture_monotonic = framebuffer_monotonic_ns();
        if (framebuffer_capture(&framebuffer, &timing) != 0) {
            fprintf(stderr, "capture failed; stopping sender\n");
            break;
        }
        FrameUpdate update = {
            .sequence = ++sequence,
            .x = 0, .y = 0,
            .width = (uint32_t)framebuffer.width,
            .height = (uint32_t)framebuffer.height,
            .frame_width = (uint32_t)framebuffer.width,
            .frame_height = (uint32_t)framebuffer.height,
            .format = FRAME_FORMAT_BGRA8888,
            .payload = framebuffer.pixels,
            .payload_bytes = (size_t)framebuffer.width * (size_t)framebuffer.height * 4,
            .capture_realtime_ns = capture_realtime,
            .capture_monotonic_ns = capture_monotonic,
            .capture_ns = timing.capture_ns,
            .convert_ns = timing.convert_ns,
            .flags = FRAME_FLAG_FULL_FRAME
        };
        uint8_t header[FRAME_HEADER_SIZE];
        encode_header(&update, header);
        uint64_t transmit_start = framebuffer_monotonic_ns();
        int send_result = send_all(client, header, sizeof(header));
        if (send_result == 0) send_result = send_all(client, update.payload, update.payload_bytes);
        uint64_t transmit_end = framebuffer_monotonic_ns();
        if (send_result != 0) {
            fprintf(stderr, "receiver disconnected: %s\n", strerror(errno));
            close(client);
            client = -1;
            continue;
        }
        uint64_t frame_end = framebuffer_monotonic_ns();
        double capture_ms = (double)timing.capture_ns / 1000000.0;
        double convert_ms = (double)timing.convert_ns / 1000000.0;
        double transmit_ms = (double)(transmit_end - transmit_start) / 1000000.0;
        double total_ms = (double)(frame_end - frame_start) / 1000000.0;
        capture_sum += capture_ms;
        convert_sum += convert_ms;
        transmit_sum += transmit_ms;
        total_sum += total_ms;
        frames++;
        bytes += sizeof(header) + update.payload_bytes;
        if (frames == 1 || frames % 10 == 0) {
            fprintf(stderr,
                    "frame=%llu capture_ms=%.3f convert_ms=%.3f transmit_ms=%.3f total_ms=%.3f bytes=%zu\n",
                    (unsigned long long)frames, capture_ms, convert_ms, transmit_ms,
                    total_ms, update.payload_bytes);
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
    double elapsed = (double)(end - start) / 1000000000.0;
    double achieved_fps = elapsed > 0 ? (double)frames / elapsed : 0;
    double throughput_mbps = elapsed > 0 ? (double)bytes * 8.0 / elapsed / 1000000.0 : 0;
    printf("{\n");
    printf("  \"region\": {\"x\": 3240, \"y\": 0, \"width\": 3120, \"height\": 1440},\n");
    printf("  \"requested_fps\": %d,\n", requested_fps);
    printf("  \"duration_seconds\": %.6f,\n", elapsed);
    printf("  \"frames\": %llu,\n", (unsigned long long)frames);
    printf("  \"achieved_fps\": %.6f,\n", achieved_fps);
    printf("  \"bytes_sent\": %llu,\n", (unsigned long long)bytes);
    printf("  \"throughput_mbps\": %.6f,\n", throughput_mbps);
    printf("  \"capture_ms_mean\": %.6f,\n", mean(capture_sum, frames));
    printf("  \"convert_ms_mean\": %.6f,\n", mean(convert_sum, frames));
    printf("  \"transmit_ms_mean\": %.6f,\n", mean(transmit_sum, frames));
    printf("  \"total_frame_ms_mean\": %.6f,\n", mean(total_sum, frames));
    printf("  \"process_cpu_percent\": %.6f,\n",
           process_cpu_percent(&process_before, &process_after, elapsed));
    printf("  \"system_cpu_percent\": %.6f,\n",
           system_cpu_percent(system_total_before, system_idle_before,
                              system_total_after, system_idle_after));
    printf("  \"encoding\": \"none (raw BGRA8888)\",\n");
    printf("  \"transport\": \"ADB reverse TCP; raw full-frame BGRA8888\"\n");
    printf("}\n");
    framebuffer_close(&framebuffer);
    return frames ? 0 : 1;
}
