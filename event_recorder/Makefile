CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Wpedantic -O2 -g \
           $(shell pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0 glib-2.0)
LDFLAGS := $(shell pkg-config --libs gstreamer-1.0 gstreamer-app-1.0 glib-2.0)

TARGET  := event_recorder
SRCS    := src/main.c src/capture.c src/gop_buffer.c src/recorder.c src/events.c
OBJS    := $(SRCS:.c=.o)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

src/%.o: src/%.c src/app.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET)
