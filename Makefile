# rainhypr - a rain animation over the wallpaper (wlr-layer-shell)

PREFIX  ?= /usr/local
CC      ?= cc
PKGS     = wayland-client wayland-egl cairo egl glesv2

# The tray icon speaks D-Bus through sd-bus. Optional: without libsystemd the
# icon is simply left out and everything else builds and runs as before.
TRAY_PKG := $(shell pkg-config --exists libsystemd && echo libsystemd)
ifneq ($(TRAY_PKG),)
PKGS    += $(TRAY_PKG)
TRAY_DEF = -DHAVE_TRAY
endif

CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += -std=c11 -Ibuild $(TRAY_DEF) $(shell pkg-config --cflags $(PKGS))
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lm

WAYLAND_SCANNER := $(shell pkg-config --variable=wayland_scanner wayland-scanner 2>/dev/null)
ifeq ($(strip $(WAYLAND_SCANNER)),)
WAYLAND_SCANNER := $(shell command -v wayland-scanner 2>/dev/null)
endif

# pkg-config is the reliable way to find the protocol XMLs, but the .pc file is
# missing on some setups, so fall back to the usual install prefixes.
WL_PROTO_DIR ?= $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)
ifeq ($(strip $(WL_PROTO_DIR)),)
WL_PROTO_DIR := $(firstword $(wildcard \
                  /usr/share/wayland-protocols \
                  /usr/local/share/wayland-protocols \
                  /run/current-system/sw/share/wayland-protocols))
endif

# The wlr protocols ship with the project in protocols/; xdg-shell is needed
# because layer-shell references the xdg_popup interface.
XML_XDG_SHELL := $(wildcard $(WL_PROTO_DIR)/stable/xdg-shell/xdg-shell.xml)

# Only complain when something is actually going to be built.
ifeq ($(filter clean uninstall,$(MAKECMDGOALS)),)
MISSING_PKGS := $(strip $(foreach p,$(PKGS),$(if $(shell pkg-config --exists $(p) && echo ok),,$(p))))
ifneq ($(MISSING_PKGS),)
$(error missing development packages for: $(MISSING_PKGS). On Arch install \
"wayland wayland-protocols cairo mesa base-devel")
endif
ifeq ($(strip $(WAYLAND_SCANNER)),)
$(error wayland-scanner not found. Install it: Arch "wayland", Debian/Ubuntu \
"libwayland-bin", Fedora "wayland-devel")
endif
ifeq ($(strip $(XML_XDG_SHELL)),)
$(error xdg-shell.xml not found under "$(WL_PROTO_DIR)". Install the \
wayland-protocols package: Arch "wayland-protocols", Debian/Ubuntu \
"wayland-protocols", Fedora "wayland-protocols-devel". If it lives somewhere \
unusual, pass the directory explicitly: make WL_PROTO_DIR=/path/to/wayland-protocols)
endif
endif

PROTO_HDRS = build/wlr-layer-shell-unstable-v1-client-protocol.h \
             build/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h \
             build/xdg-shell-client-protocol.h
PROTO_SRCS = build/wlr-layer-shell-unstable-v1-protocol.c \
             build/wlr-foreign-toplevel-management-unstable-v1-protocol.c \
             build/xdg-shell-protocol.c

OBJS = build/rainhypr.o build/gpu.o build/tray.o $(PROTO_SRCS:.c=.o)

all: rainhypr

rainhypr: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

build:
	@mkdir -p build

# The protocols that ship in protocols/ - layer shell and foreign toplevel.
build/%-client-protocol.h: protocols/%.xml | build
	$(WAYLAND_SCANNER) client-header $< $@

build/%-protocol.c: protocols/%.xml | build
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
