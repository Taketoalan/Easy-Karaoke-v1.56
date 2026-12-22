CC=gcc
CFLAGS=-Wall -Wextra -O2 $(shell pkg-config --cflags gtk+-3.0 json-glib-1.0 libcurl)
LDFLAGS=$(shell pkg-config --libs gtk+-3.0 json-glib-1.0 libcurl) -lpthread

TARGET=Easy-Karaoke-v1.56

all: $(TARGET)

$(TARGET): main.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
