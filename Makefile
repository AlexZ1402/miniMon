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

# Windows x64 single .exe (cross-compile with mingw-w64)
WINCC   ?= x86_64-w64-mingw32-gcc
WINRES  ?= x86_64-w64-mingw32-windres
WINEXE  = build/MiniMon-0.7b-win-x64_test.exe

windows: $(WINEXE)

$(WINEXE): src/minimon_win.c packaging/minimon_win.rc packaging/minimon.ico
	@mkdir -p build
	$(WINRES) -I packaging packaging/minimon_win.rc -O coff -o build/minimon_win.res
	$(WINCC) -O2 -Wall -Wextra -Wno-missing-field-initializers -municode -mwindows -static -s -o $@ src/minimon_win.c build/minimon_win.res \
		-lgdi32 -luser32 -lpsapi -lshell32

.PHONY: windows
