CC      ?= gcc
CFLAGS  ?= -O2
CFLAGS  += -std=c11 -Wall -Wextra -Wno-unused-parameter -Iprotocols -Isrc
PKGS    := wayland-client wayland-egl egl glesv2 libavformat libavcodec libavutil libswscale json-c

PREFIX  ?= /usr/local
DESTDIR ?=

DAEMON_CFLAGS  := $(CFLAGS) $(shell pkg-config --cflags $(PKGS))
DAEMON_LDFLAGS := $(LDFLAGS) $(shell pkg-config --libs $(PKGS)) -lm

WL_SCANNER    := $(shell pkg-config --variable=wayland_scanner wayland-scanner)
WL_PROTO_DIR  := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
XDG_SHELL_XML  := $(WL_PROTO_DIR)/stable/xdg-shell/xdg-shell.xml
VIEWPORTER_XML := $(WL_PROTO_DIR)/stable/viewporter/viewporter.xml

# wlr-layer-shell is shipped in protocols/ (no network needed); the system copy is not required.
WLR_LAYER_XML := protocols/wlr-layer-shell-unstable-v1.xml

PROTO_SRCS := protocols/xdg-shell-protocol.c protocols/wlr-layer-shell-unstable-v1-protocol.c protocols/viewporter-protocol.c
PROTO_HDRS := protocols/xdg-shell-client-protocol.h protocols/wlr-layer-shell-unstable-v1-client-protocol.h protocols/viewporter-client-protocol.h

DAEMON_SRCS := src/main.c src/decoder.c src/renderer.c src/hyprland.c src/ipc.c src/snapshot.c $(PROTO_SRCS)
DAEMON_OBJS := $(DAEMON_SRCS:.c=.o)

TARGET     := wlvid
CTL_TARGET := wlvid-ctl

.PHONY: all clean install uninstall

all: $(TARGET) $(CTL_TARGET)

protocols/xdg-shell-client-protocol.h: $(XDG_SHELL_XML)
	$(WL_SCANNER) client-header $< $@
protocols/xdg-shell-protocol.c: $(XDG_SHELL_XML)
	$(WL_SCANNER) private-code $< $@
protocols/viewporter-client-protocol.h: $(VIEWPORTER_XML)
	$(WL_SCANNER) client-header $< $@
protocols/viewporter-protocol.c: $(VIEWPORTER_XML)
	$(WL_SCANNER) private-code $< $@
protocols/wlr-layer-shell-unstable-v1-client-protocol.h: $(WLR_LAYER_XML)
	$(WL_SCANNER) client-header $< $@
protocols/wlr-layer-shell-unstable-v1-protocol.c: $(WLR_LAYER_XML)
	$(WL_SCANNER) private-code $< $@

# the generated xdg-shell header is needed by the layer-shell header
protocols/wlr-layer-shell-unstable-v1-client-protocol.h: protocols/xdg-shell-client-protocol.h

$(DAEMON_OBJS): $(PROTO_HDRS) src/wlvid.h

%.o: %.c
	$(CC) $(DAEMON_CFLAGS) -c $< -o $@

$(TARGET): $(DAEMON_OBJS)
	$(CC) $(DAEMON_OBJS) -o $@ $(DAEMON_LDFLAGS)

$(CTL_TARGET): src/wlvid-ctl.c
	$(CC) $(CFLAGS) $(LDFLAGS) $< -o $@

install: $(TARGET) $(CTL_TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)
	install -Dm755 $(CTL_TARGET) $(DESTDIR)$(PREFIX)/bin/$(CTL_TARGET)
	install -Dm755 contrib/wlvid-changer.sh $(DESTDIR)$(PREFIX)/bin/wlvid-changer

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET) $(DESTDIR)$(PREFIX)/bin/$(CTL_TARGET) $(DESTDIR)$(PREFIX)/bin/wlvid-changer

clean:
	rm -f $(DAEMON_OBJS) $(TARGET) $(CTL_TARGET) $(PROTO_SRCS) $(PROTO_HDRS)
