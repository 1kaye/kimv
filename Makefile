CC         ?= gcc
PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
DATADIR    ?= $(PREFIX)/share
SYSCONFDIR ?= /etc

KBIT_DIR ?= ../kbit
ifneq ($(wildcard $(KBIT_DIR)/include/kbit.h),)
KBIT_CFLAGS  := -I$(KBIT_DIR)/include
KBIT_LIBS    := $(KBIT_DIR)/libkbit.a
KBIT_WL_LIBS := $(shell pkg-config --libs wayland-client wayland-cursor xkbcommon)
KBIT_ASAN_SRCS := $(KBIT_DIR)/src/kbit_font.c $(KBIT_DIR)/src/kbit_toml.c
else
KBIT_CFLAGS  := $(shell pkg-config --cflags kbit)
KBIT_LIBS    := $(shell pkg-config --libs kbit)
KBIT_WL_LIBS :=
KBIT_ASAN_SRCS :=
endif

PKGS       := xkbcommon libturbojpeg libpng libwebpdecoder libwebpdemux libnsgif
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS))
PKG_LIBS   := $(shell pkg-config --libs $(PKGS)) -lm

CFLAGS     ?= -O3 -pipe
ALL_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
              -ffunction-sections -fdata-sections -Isrc $(KBIT_CFLAGS) $(PKG_CFLAGS) $(CFLAGS)
LDFLAGS    ?=

CORE_SRCS := \
	src/image.c \
	src/render.c \
	src/list.c \
	src/config.c

APP_SRCS := $(CORE_SRCS) src/main.c

OBJ_DIR   := build/obj
APP_OBJS  := $(APP_SRCS:%.c=$(OBJ_DIR)/%.o)
CORE_OBJS := $(CORE_SRCS:%.c=$(OBJ_DIR)/%.o)

.PHONY: all test proptest test-asan clean install uninstall

all: kimv

$(OBJ_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

kimv: $(APP_OBJS)
	$(CC) $(APP_OBJS) $(KBIT_LIBS) -Wl,--gc-sections $(LDFLAGS) $(KBIT_WL_LIBS) $(PKG_LIBS) -o $@

TEST_PKGS := libturbojpeg libpng libwebp libwebpdemux libnsgif xkbcommon
TEST_LIBS := $(shell pkg-config --libs $(TEST_PKGS)) -lm

build/test_kimv: tests/test_kimv.c $(CORE_OBJS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) tests/test_kimv.c $(CORE_OBJS) $(KBIT_LIBS) -Wl,--gc-sections $(LDFLAGS) $(TEST_LIBS) -o $@

build/test_props: tests/test_props.c $(CORE_OBJS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) tests/test_props.c $(CORE_OBJS) $(KBIT_LIBS) -Wl,--gc-sections $(LDFLAGS) $(TEST_LIBS) -o $@

proptest: build/test_props
	./build/test_props

test: build/test_kimv build/test_props
	./build/test_kimv
	./build/test_props

ASAN_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter \
               -Isrc $(KBIT_CFLAGS) $(PKG_CFLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
ASAN_LDFLAGS := -fsanitize=address,undefined
ASAN_KBIT_LINK := $(if $(KBIT_ASAN_SRCS),$(KBIT_ASAN_SRCS),$(KBIT_LIBS))

test-asan:
	@mkdir -p build
	$(CC) $(ASAN_CFLAGS) tests/test_kimv.c $(CORE_SRCS) $(ASAN_KBIT_LINK) $(ASAN_LDFLAGS) $(TEST_LIBS) -o build/test_kimv_asan
	$(CC) $(ASAN_CFLAGS) tests/test_props.c $(CORE_SRCS) $(ASAN_KBIT_LINK) $(ASAN_LDFLAGS) $(TEST_LIBS) -o build/test_props_asan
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
