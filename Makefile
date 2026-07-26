# rainhypr - a rain animation over the wallpaper (wlr-layer-shell)

PREFIX  ?= /usr/local
CC      ?= cc
PKGS     = wayland-client wayland-egl cairo egl glesv2

CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += -std=c11 -Ibuild $(shell pkg-config --cflags $(PKGS))
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lm

WAYLAND_SCANNER := $(shell pkg-config --variable=wayland_scanner wayland-scanner)
WL_PROTO_DIR    := $(shell pkg-config --variable=pkgdatadir wayland-protocols)

# The layer shell protocol ships with the project; xdg-shell is needed because
# layer-shell references the xdg_popup interface.
XML_LAYER_SHELL := protocols/wlr-layer-shell-unstable-v1.xml
XML_XDG_SHELL   := $(WL_PROTO_DIR)/stable/xdg-shell/xdg-shell.xml

PROTO_HDRS = build/wlr-layer-shell-unstable-v1-client-protocol.h \
             build/xdg-shell-client-protocol.h
PROTO_SRCS = build/wlr-layer-shell-unstable-v1-protocol.c \
             build/xdg-shell-protocol.c

OBJS = build/rainhypr.o build/gpu.o $(PROTO_SRCS:.c=.o)

all: rainhypr

rainhypr: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

build:
	@mkdir -p build

build/wlr-layer-shell-unstable-v1-client-protocol.h: $(XML_LAYER_SHELL) | build
	$(WAYLAND_SCANNER) client-header $< $@

build/wlr-layer-shell-unstable-v1-protocol.c: $(XML_LAYER_SHELL) | build
	$(WAYLAND_SCANNER) private-code $< $@

build/xdg-shell-client-protocol.h: $(XML_XDG_SHELL) | build
	$(WAYLAND_SCANNER) client-header $< $@

build/xdg-shell-protocol.c: $(XML_XDG_SHELL) | build
	$(WAYLAND_SCANNER) private-code $< $@

build/%.o: build/%.c $(PROTO_HDRS) | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/%.o: src/%.c src/rainhypr.h $(PROTO_HDRS) | build
	$(CC) $(CFLAGS) -c -o $@ $<

install: rainhypr
	install -Dm755 rainhypr $(DESTDIR)$(PREFIX)/bin/rainhypr

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/rainhypr

clean:
	rm -rf build rainhypr

.PHONY: all install uninstall clean
