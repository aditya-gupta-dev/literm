# literm — builds the `li` terminal.
# Default installs for the current user (no sudo). System-wide: sudo make install PREFIX=/usr/local
PREFIX  ?= $(HOME)/.local
CXX     ?= g++
CC      ?= gcc
PROTO   := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
SCANNER := $(shell pkg-config --variable=wayland_scanner wayland-scanner 2>/dev/null || echo wayland-scanner)

OPT      = -Os -fno-math-errno -flto -ffunction-sections -fdata-sections
CXXFLAGS = -std=c++20 $(OPT) -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
           -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-asynchronous-unwind-tables \
           -Igen $(shell pkg-config --cflags wayland-client xkbcommon)
CFLAGS   = $(OPT) -Igen
LDFLAGS  = $(OPT) -Wl,--gc-sections,--as-needed,-O1,-z,relro,-z,now -s
LIBS     = $(shell pkg-config --libs wayland-client xkbcommon)

GEN_H = gen/xdg-shell-client-protocol.h gen/cursor-shape-v1-client-protocol.h
GEN_O = gen/xdg-shell-protocol.o gen/cursor-shape-v1-protocol.o gen/tablet-unstable-v2-protocol.o
OBJ   = src/main.o src/term.o src/font.o src/config.o

li: $(OBJ) $(GEN_O)
	$(CC) $(LDFLAGS) -o $@ $^ $(LIBS)   # C driver: no libstdc++ linked

# parsing and drawing: worth ~16 KB of code
src/term.o src/main.o: OPT += -O2

src/%.o: src/%.cpp src/li.h $(GEN_H)
	$(CXX) $(CXXFLAGS) -c -o $@ $<

gen/%.o: gen/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

gen/xdg-shell-client-protocol.h:
	@mkdir -p gen
	$(SCANNER) client-header $(PROTO)/stable/xdg-shell/xdg-shell.xml $@
gen/xdg-shell-protocol.c:
	@mkdir -p gen
	$(SCANNER) private-code $(PROTO)/stable/xdg-shell/xdg-shell.xml $@
gen/cursor-shape-v1-client-protocol.h:
	@mkdir -p gen
	$(SCANNER) client-header $(PROTO)/staging/cursor-shape/cursor-shape-v1.xml $@
gen/cursor-shape-v1-protocol.c:
	@mkdir -p gen
	$(SCANNER) private-code $(PROTO)/staging/cursor-shape/cursor-shape-v1.xml $@
gen/tablet-unstable-v2-protocol.c:
	@mkdir -p gen
	$(SCANNER) private-code $(PROTO)/unstable/tablet/tablet-unstable-v2.xml $@

BINDIR  = $(DESTDIR)$(PREFIX)/bin
APPDIR  = $(DESTDIR)$(PREFIX)/share/applications
ICONDIR = $(DESTDIR)$(PREFIX)/share/icons/hicolor

# Installs li, its launcher entry and icon so app launchers (rofi, fuzzel, wofi, ...) list it.
install: li
	install -Dm755 li $(BINDIR)/li
	install -Dm644 assets/li.svg $(ICONDIR)/scalable/apps/li.svg
	sed 's|^Exec=.*|Exec=$(PREFIX)/bin/li|' li.desktop > li.desktop.tmp
	install -Dm644 li.desktop.tmp $(APPDIR)/li.desktop
	rm -f li.desktop.tmp
	-update-desktop-database -q $(APPDIR) 2>/dev/null || true
	-gtk-update-icon-cache -q -t -f $(ICONDIR) 2>/dev/null || true
	@echo "installed: $(PREFIX)/bin/li (+ launcher entry and icon)"

uninstall:
	rm -f $(BINDIR)/li $(APPDIR)/li.desktop $(ICONDIR)/scalable/apps/li.svg
	-update-desktop-database -q $(APPDIR) 2>/dev/null || true

clean:
	rm -rf li src/*.o gen tests/term_test

.PHONY: install uninstall clean
.SECONDARY:

test: tests/term_test.cpp src/term.cpp src/li.h src/wcwidth.h
	$(CXX) -std=c++20 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
		-o tests/term_test tests/term_test.cpp src/term.cpp
	./tests/term_test

.PHONY: test
