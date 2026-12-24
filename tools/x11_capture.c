#define _GNU_SOURCE
#include "framebuffer.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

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

static int compare_double(const void *left, const void *right) {
    double a = *(const double *)left;
    double b = *(const double *)right;
    return (a > b) - (a < b);
}

static double percentile(double *values, size_t count, double fraction) {
    if (!count) return 0;
    qsort(values, count, sizeof(*values), compare_double);
    size_t index = (size_t)((double)(count - 1) * fraction + 0.5);
    return values[index];
}

static void sleep_until(uint64_t deadline) {
    struct timespec ts = {
        .tv_sec = (time_t)(deadline / 1000000000ULL),
        .tv_nsec = (long)(deadline % 1000000000ULL)
    };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

static int do_capture(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s capture X Y WIDTH HEIGHT [OUTPUT.ppm]\n", argv[0]);
        return 2;
    }
    Framebuffer framebuffer;
    if (framebuffer_open(&framebuffer, atoi(argv[2]), atoi(argv[3]),
                         atoi(argv[4]), atoi(argv[5])) != 0) {
        framebuffer_close(&framebuffer);
        return 1;
    }
    FramebufferTiming timing = {0};
    if (framebuffer_capture(&framebuffer, &timing) != 0) {
        framebuffer_close(&framebuffer);
        return 1;
    }
    printf("{\n");
    printf("  \"region\": {\"x\": %d, \"y\": %d, \"width\": %d, \"height\": %d},\n",
           framebuffer.x, framebuffer.y, framebuffer.width, framebuffer.height);
    printf("  \"image\": {\"width\": %d, \"height\": %d, \"bytes_per_line\": %d, \"bits_per_pixel\": %d},\n",
           framebuffer.image->width, framebuffer.image->height,
           framebuffer.image->bytes_per_line, framebuffer.image->bits_per_pixel);
    printf("  \"capture_ms\": %.6f,\n", (double)timing.capture_ns / 1000000.0);
    printf("  \"convert_ms\": %.6f,\n", (double)timing.convert_ns / 1000000.0);
    printf("  \"transport\": \"MIT-SHM\",\n");
    printf("  \"samples\": [\n");
    int xs[5] = {0, framebuffer.width / 2, framebuffer.width - 1,
                 framebuffer.width / 4, (3 * framebuffer.width) / 4};
    int ys[5] = {0, framebuffer.height / 2, framebuffer.height - 1,
                 framebuffer.height / 4, (3 * framebuffer.height) / 4};
    for (int i = 0; i < 5; i++) {
        size_t offset = ((size_t)ys[i] * (size_t)framebuffer.width + (size_t)xs[i]) * 4;
        printf("    {\"x\": %d, \"y\": %d, \"rgba\": [%u, %u, %u, %u]}%s\n",
               xs[i], ys[i], framebuffer.pixels[offset + 2], framebuffer.pixels[offset + 1],
               framebuffer.pixels[offset], framebuffer.pixels[offset + 3],
               i == 4 ? "" : ",");
    }
    printf("  ],\n");
    if (argc >= 7) {
        if (framebuffer_write_ppm(&framebuffer, argv[6]) != 0) {
            framebuffer_close(&framebuffer);
            return 1;
        }
        printf("  \"ppm\": \"%s\"\n", argv[6]);
    } else {
        printf("  \"ppm\": null\n");
    }
    printf("}\n");
    framebuffer_close(&framebuffer);
    return 0;
}

static int do_benchmark(int argc, char **argv) {
    if (argc < 8) {
        fprintf(stderr, "usage: %s benchmark X Y WIDTH HEIGHT FPS SECONDS\n", argv[0]);
        return 2;
    }
    int requested_fps = atoi(argv[6]);
    double requested_seconds = atof(argv[7]);
    if (requested_fps <= 0 || requested_seconds <= 0) return 2;

    Framebuffer framebuffer;
    if (framebuffer_open(&framebuffer, atoi(argv[2]), atoi(argv[3]),
                         atoi(argv[4]), atoi(argv[5])) != 0) {
        framebuffer_close(&framebuffer);
        return 1;
    }
    FramebufferTiming warmup = {0};
    if (framebuffer_capture(&framebuffer, &warmup) != 0) {
        framebuffer_close(&framebuffer);
        return 1;
    }

    size_t capacity = 1024, count = 0;
    double *capture_ms = malloc(capacity * sizeof(*capture_ms));
    double *convert_ms = malloc(capacity * sizeof(*convert_ms));
    double *interval_ms = malloc(capacity * sizeof(*interval_ms));
    if (!capture_ms || !convert_ms || !interval_ms) {
        free(capture_ms); free(convert_ms); free(interval_ms);
        framebuffer_close(&framebuffer);
        return 1;
    }

    unsigned long long system_total_before = 0, system_idle_before = 0;
    unsigned long long system_total_after = 0, system_idle_after = 0;
    struct rusage process_before = {0}, process_after = {0};
    read_system_cpu(&system_total_before, &system_idle_before);
    getrusage(RUSAGE_SELF, &process_before);

    uint64_t interval_ns = 1000000000ULL / (uint64_t)requested_fps;
    uint64_t start = framebuffer_monotonic_ns();
    uint64_t next = start;
    uint64_t previous_capture_start = start;
    while (framebuffer_monotonic_ns() - start < (uint64_t)(requested_seconds * 1000000000.0)) {
        uint64_t now = framebuffer_monotonic_ns();
        if (next > now) sleep_until(next);
        uint64_t capture_start = framebuffer_monotonic_ns();
        FramebufferTiming timing = {0};
        if (framebuffer_capture(&framebuffer, &timing) != 0) {
            free(capture_ms); free(convert_ms); free(interval_ms);
            framebuffer_close(&framebuffer);
            return 1;
        }
        uint64_t capture_end = framebuffer_monotonic_ns();
        if (count == capacity) {
            capacity *= 2;
            double *new_capture = realloc(capture_ms, capacity * sizeof(*capture_ms));
            double *new_convert = realloc(convert_ms, capacity * sizeof(*convert_ms));
            double *new_interval = realloc(interval_ms, capacity * sizeof(*interval_ms));
            if (!new_capture || !new_convert || !new_interval) {
                free(new_capture); free(new_convert); free(new_interval);
                framebuffer_close(&framebuffer);
                return 1;
            }
            capture_ms = new_capture; convert_ms = new_convert; interval_ms = new_interval;
        }
        capture_ms[count] = (double)timing.capture_ns / 1000000.0;
        convert_ms[count] = (double)timing.convert_ns / 1000000.0;
        interval_ms[count] = (double)(capture_start - previous_capture_start) / 1000000.0;
        previous_capture_start = capture_start;
        count++;
        next += interval_ns;
        if (next < capture_end) next = capture_end + interval_ns;
    }
    uint64_t end = framebuffer_monotonic_ns();
    read_system_cpu(&system_total_after, &system_idle_after);
    getrusage(RUSAGE_SELF, &process_after);
    double elapsed = (double)(end - start) / 1000000000.0;
    double achieved_fps = elapsed > 0 ? (double)count / elapsed : 0;
    double bytes_per_frame = (double)framebuffer.width * (double)framebuffer.height * 4.0;
    double throughput_mbps = elapsed > 0 ? (double)count * bytes_per_frame * 8.0 / elapsed / 1000000.0 : 0;
    double process_cpu = process_cpu_percent(&process_before, &process_after, elapsed);
    double system_cpu = system_cpu_percent(system_total_before, system_idle_before,
                                           system_total_after, system_idle_after);

    printf("{\n");
    printf("  \"region\": {\"x\": %d, \"y\": %d, \"width\": %d, \"height\": %d},\n",
           framebuffer.x, framebuffer.y, framebuffer.width, framebuffer.height);
    printf("  \"requested_fps\": %d,\n", requested_fps);
    printf("  \"duration_seconds\": %.6f,\n", elapsed);
    printf("  \"frames\": %zu,\n", count);
    printf("  \"achieved_fps\": %.6f,\n", achieved_fps);
    printf("  \"throughput_mbps\": %.6f,\n", throughput_mbps);
    printf("  \"capture_ms\": {\"mean\": %.6f, \"median\": %.6f, \"p95\": %.6f, \"max\": %.6f},\n",
           count ? ({ double sum = 0; for (size_t i = 0; i < count; i++) sum += capture_ms[i]; sum / count; }) : 0,
           percentile(capture_ms, count, 0.50), percentile(capture_ms, count, 0.95),
           count ? ({ double max = 0; for (size_t i = 0; i < count; i++) if (capture_ms[i] > max) max = capture_ms[i]; max; }) : 0);
    printf("  \"convert_ms\": {\"mean\": %.6f, \"median\": %.6f, \"p95\": %.6f, \"max\": %.6f},\n",
           count ? ({ double sum = 0; for (size_t i = 0; i < count; i++) sum += convert_ms[i]; sum / count; }) : 0,
           percentile(convert_ms, count, 0.50), percentile(convert_ms, count, 0.95),
           count ? ({ double max = 0; for (size_t i = 0; i < count; i++) if (convert_ms[i] > max) max = convert_ms[i]; max; }) : 0);
    printf("  \"frame_interval_ms\": {\"mean\": %.6f, \"median\": %.6f, \"p95\": %.6f},\n",
           count ? ({ double sum = 0; for (size_t i = 0; i < count; i++) sum += interval_ms[i]; sum / count; }) : 0,
           percentile(interval_ms, count, 0.50), percentile(interval_ms, count, 0.95));
    printf("  \"process_cpu_percent\": %.6f,\n", process_cpu);
    printf("  \"system_cpu_percent\": %.6f,\n", system_cpu);
    printf("  \"encoding\": \"none (raw BGRA8888)\",\n");
    printf("  \"transport\": \"MIT-SHM capture; raw BGRA framebuffer\"\n");
    printf("}\n");

    free(capture_ms); free(convert_ms); free(interval_ms);
    framebuffer_close(&framebuffer);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "capture") == 0) return do_capture(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "benchmark") == 0) return do_benchmark(argc, argv);
    fprintf(stderr, "usage: %s capture|benchmark ...\n", argv[0]);
    return 2;
}
