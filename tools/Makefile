CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDLIBS = -lX11 -lXext -lXfixes
all: x11_capture frame_sender preflight test_tiles x11_move_demo cap_harness
x11_capture: x11_capture.c framebuffer.c framebuffer.h
	$(CC) $(CFLAGS) x11_capture.c framebuffer.c -o $@ $(LDLIBS)
frame_sender: frame_sender.c framebuffer.c framebuffer.h protocol.h preflight.c preflight.h tiles.c tiles.h
	$(CC) $(CFLAGS) frame_sender.c framebuffer.c preflight.c tiles.c -o $@ $(LDLIBS) -lXrandr
preflight: preflight.c preflight.h
	$(CC) $(CFLAGS) -DPREFLIGHT_STANDALONE preflight.c -o $@ -lX11 -lXrandr
test_tiles: test_tiles.c tiles.c tiles.h
	$(CC) $(CFLAGS) test_tiles.c tiles.c -o $@
x11_move_demo: x11_move_demo.c
	$(CC) $(CFLAGS) x11_move_demo.c -o $@ -lX11
cap_harness: cap_harness.c
	$(CC) $(CFLAGS) cap_harness.c -o $@ -lX11 -lXcomposite -lXext
test: test_tiles
	./test_tiles
.PHONY: all test
