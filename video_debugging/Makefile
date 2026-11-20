CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Wpedantic -O2 -g \
           $(shell pkg-config --cflags gstreamer-1.0 glib-2.0 cairo)
LDFLAGS := $(shell pkg-config --libs gstreamer-1.0 glib-2.0 cairo)

TARGETS := udp_sender udp_receiver

.PHONY: all clean

all: $(TARGETS)

udp_sender: src/sender.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

udp_receiver: src/receiver.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGETS)
