CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDLIBS = -lX11 -lXext -lXfixes
all: x11_capture frame_sender preflight
x11_capture: x11_capture.c framebuffer.c framebuffer.h
	$(CC) $(CFLAGS) x11_capture.c framebuffer.c -o $@ $(LDLIBS)
frame_sender: frame_sender.c framebuffer.c framebuffer.h protocol.h preflight.c preflight.h
	$(CC) $(CFLAGS) frame_sender.c framebuffer.c preflight.c -o $@ $(LDLIBS) -lXrandr
preflight: preflight.c preflight.h
	$(CC) $(CFLAGS) -DPREFLIGHT_STANDALONE preflight.c -o $@ -lX11 -lXrandr
.PHONY: all
