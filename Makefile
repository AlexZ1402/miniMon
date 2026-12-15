CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
# gnu11 keeps glibc symbol versions old (no __isoc23_*), so the binary runs on older distros
CFLAGS  += -std=gnu11 $(shell pkg-config --cflags xft x11)
LDLIBS  += $(shell pkg-config --libs xft x11)

build/minimon: src/minimon.c
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS) -s

clean:
	rm -rf build MiniMon*.AppImage dist

.PHONY: clean
