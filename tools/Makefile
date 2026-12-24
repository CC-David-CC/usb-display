CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDLIBS = -lX11 -lXext -lXfixes
all: x11_capture frame_sender
x11_capture: x11_capture.c framebuffer.c framebuffer.h
	$(CC) $(CFLAGS) x11_capture.c framebuffer.c -o $@ $(LDLIBS)
frame_sender: frame_sender.c framebuffer.c framebuffer.h protocol.h
	$(CC) $(CFLAGS) frame_sender.c framebuffer.c -o $@ $(LDLIBS)
.PHONY: all
