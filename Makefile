CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags ncursesw vterm)
LDFLAGS := $(shell pkg-config --libs ncursesw vterm)
TARGET  := serial-tui
PREFIX  := $(HOME)/.local/bin

.PHONY: all install clean

all: $(TARGET)

$(TARGET): serial_tui.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

install: $(TARGET)
	install -d $(PREFIX)
	install -m 0755 $(TARGET) $(PREFIX)/$(TARGET)

clean:
	rm -f $(TARGET)
