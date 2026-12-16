CC         ?= gcc
PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
DATADIR    ?= $(PREFIX)/share
SYSCONFDIR ?= /etc

WL_PROTO := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
PKGS     := wayland-client wayland-cursor xkbcommon libturbojpeg libpng libwebpdecoder libwebpdemux libnsgif
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS   := $(shell pkg-config --libs $(PKGS)) -lm

CFLAGS   ?= -O3 -pipe
ALL_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter -Isrc -Ibuild/proto $(PKG_CFLAGS) $(CFLAGS)
LDFLAGS  ?=

PROTO_DIR := build/proto
PROTOS := \
	$(PROTO_DIR)/xdg-shell-client-protocol.c \
	$(PROTO_DIR)/xdg-decoration-unstable-v1-client-protocol.c \
	$(PROTO_DIR)/viewporter-client-protocol.c \
	$(PROTO_DIR)/fractional-scale-v1-client-protocol.c \
	$(PROTO_DIR)/tablet-unstable-v2-client-protocol.c \
	$(PROTO_DIR)/cursor-shape-v1-client-protocol.c \
	$(PROTO_DIR)/xdg-foreign-unstable-v2-client-protocol.c

PROTO_HDRS := $(PROTOS:.c=.h)

CORE_SRCS := \
	src/font.c \
	src/image.c \
	src/render.c \
	src/list.c \
	src/config.c

APP_SRCS := $(CORE_SRCS) src/wl.c src/main.c

OBJ_DIR   := build/obj
APP_OBJS  := $(APP_SRCS:%.c=$(OBJ_DIR)/%.o) $(PROTOS:%.c=$(OBJ_DIR)/%.o)
CORE_OBJS := $(CORE_SRCS:%.c=$(OBJ_DIR)/%.o)

.PHONY: all test proptest test-asan clean install uninstall

all: kimv

$(PROTO_DIR)/xdg-shell-client-protocol.h: $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/xdg-shell-client-protocol.c: $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/xdg-decoration-unstable-v1-client-protocol.h: $(WL_PROTO)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/xdg-decoration-unstable-v1-client-protocol.c: $(WL_PROTO)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/viewporter-client-protocol.h: $(WL_PROTO)/stable/viewporter/viewporter.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/viewporter-client-protocol.c: $(WL_PROTO)/stable/viewporter/viewporter.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/fractional-scale-v1-client-protocol.h: $(WL_PROTO)/staging/fractional-scale/fractional-scale-v1.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/fractional-scale-v1-client-protocol.c: $(WL_PROTO)/staging/fractional-scale/fractional-scale-v1.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/tablet-unstable-v2-client-protocol.h: $(WL_PROTO)/unstable/tablet/tablet-unstable-v2.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/tablet-unstable-v2-client-protocol.c: $(WL_PROTO)/unstable/tablet/tablet-unstable-v2.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/cursor-shape-v1-client-protocol.h: $(WL_PROTO)/staging/cursor-shape/cursor-shape-v1.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/cursor-shape-v1-client-protocol.c: $(WL_PROTO)/staging/cursor-shape/cursor-shape-v1.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR)/xdg-foreign-unstable-v2-client-protocol.h: $(WL_PROTO)/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_DIR)/xdg-foreign-unstable-v2-client-protocol.c: $(WL_PROTO)/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml
	@mkdir -p $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(OBJ_DIR)/%.o: %.c $(PROTO_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

kimv: $(APP_OBJS)
	$(CC) $(APP_OBJS) $(LDFLAGS) $(PKG_LIBS) -o $@

TEST_PKGS := libturbojpeg libpng libwebp libwebpdemux libnsgif xkbcommon
TEST_LIBS := $(shell pkg-config --libs $(TEST_PKGS)) -lm

build/test_kimv: tests/test_kimv.c $(CORE_OBJS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) tests/test_kimv.c $(CORE_OBJS) $(LDFLAGS) $(TEST_LIBS) -o $@

build/test_props: tests/test_props.c $(CORE_OBJS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) tests/test_props.c $(CORE_OBJS) $(LDFLAGS) $(TEST_LIBS) -o $@

proptest: build/test_props
	./build/test_props

test: build/test_kimv build/test_props
	./build/test_kimv
	./build/test_props

ASAN_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter -Isrc -Ibuild/proto $(PKG_CFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
ASAN_LDFLAGS := -fsanitize=address,undefined

test-asan: $(PROTO_HDRS)
	@mkdir -p build
	$(CC) $(ASAN_CFLAGS) tests/test_kimv.c $(CORE_SRCS) $(ASAN_LDFLAGS) $(TEST_LIBS) -o build/test_kimv_asan
	$(CC) $(ASAN_CFLAGS) tests/test_props.c $(CORE_SRCS) $(ASAN_LDFLAGS) $(TEST_LIBS) -o build/test_props_asan
	./build/test_kimv_asan
	./build/test_props_asan

install: kimv
	install -Dm755 kimv $(DESTDIR)$(BINDIR)/kimv
	install -Dm644 assets/kimv.desktop $(DESTDIR)$(DATADIR)/applications/kimv.desktop
	install -Dm644 assets/kimv.svg $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/kimv.svg
	install -Dm644 assets/config.toml $(DESTDIR)$(SYSCONFDIR)/kimv/config.toml
	install -Dm644 LICENSE $(DESTDIR)$(DATADIR)/licenses/kimv/LICENSE

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/kimv
	rm -f $(DESTDIR)$(DATADIR)/applications/kimv.desktop
	rm -f $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/kimv.svg
	rm -f $(DESTDIR)$(SYSCONFDIR)/kimv/config.toml
	rm -f $(DESTDIR)$(DATADIR)/licenses/kimv/LICENSE

clean:
	rm -rf build kimv
