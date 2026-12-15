#include "wl.h"

#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

struct dnd_offer {
	struct wl_data_offer *offer;
	bool has_uri_list;
	bool has_text_utf8;
	bool has_text_plain;
};

struct shm_slot {
	struct wl_buffer *buffer;
	uint32_t *pixels;
	size_t bytes;
	int w, h;
	bool busy;
	bool destroy_on_release;
};

struct kimv_wl {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct xdg_wm_base *wm_base;
	struct zxdg_decoration_manager_v1 *deco_mgr;
	struct wp_viewporter *viewporter;
	struct wp_fractional_scale_manager_v1 *frac_mgr;
	struct wp_cursor_shape_manager_v1 *cursor_shape_mgr;
	struct wp_cursor_shape_device_v1 *cursor_shape_dev;
	struct wl_cursor_theme *cursor_theme;
	struct wl_surface *cursor_surface;
	struct wl_data_device_manager *data_dev_mgr;
	uint32_t data_dev_mgr_ver;
	struct wl_data_device *data_device;
	struct dnd_offer *dnd_offer;
	uint32_t dnd_serial;
	bool enable_dnd;

	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	struct zxdg_toplevel_decoration_v1 *deco;
	struct wp_viewport *viewport;
	struct wp_fractional_scale_v1 *frac_scale;

	struct xkb_context *xkb_ctx;
	struct xkb_keymap *xkb_keymap;
	struct xkb_state *xkb_state;

	struct shm_slot slots[2];
	int active_slot;
	struct wl_callback *frame_cb;
	bool frame_pending;

	int init_w, init_h;
	int logical_w, logical_h;
	int phys_w, phys_h;
	int pending_w, pending_h;
	int scale_120; /* 120 = 1.0x, 150 = 1.25x, 240 = 2.0x */
	bool configured;
	bool fullscreen;
	bool pending_fs;

	/* Pointer state */
	double ptr_x, ptr_y;
	uint32_t ptr_enter_serial;
	bool dragging;

	/* Key repeat state */
	int repeat_rate;  /* chars/sec */
	int repeat_delay; /* ms */
	bool repeating;
	uint32_t repeat_keycode;
	int64_t next_repeat_ns;

	struct kimv_wl_callbacks cbs;
	void *ud;
};

static int64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void slot_destroy(struct shm_slot *s) {
	if (s->buffer) {
		wl_buffer_destroy(s->buffer);
		s->buffer = NULL;
	}
	if (s->pixels && s->bytes > 0) {
		munmap(s->pixels, s->bytes);
		s->pixels = NULL;
	}
	s->bytes = 0;
	s->w = 0;
	s->h = 0;
	s->busy = false;
	s->destroy_on_release = false;
}

static void buf_release(void *data, struct wl_buffer *buf) {
	(void)buf;
	struct shm_slot *s = (struct shm_slot *)data;
	s->busy = false;
	if (s->destroy_on_release)
		slot_destroy(s);
}

static const struct wl_buffer_listener buf_listener = {
	.release = buf_release,
};

static bool slot_ensure(struct kimv_wl *wl, struct shm_slot *s, int w, int h) {
	if (s->buffer && s->w == w && s->h == h)
		return true;
	slot_destroy(s);
	if (w <= 0 || h <= 0 || !wl->shm)
		return false;

	size_t stride = (size_t)w * 4u;
	size_t bytes = stride * (size_t)h;
	int fd = memfd_create("kimv-shm", MFD_CLOEXEC);
	if (fd < 0)
		return false;
	if (ftruncate(fd, (off_t)bytes) != 0) {
		close(fd);
		return false;
	}
	void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) {
		close(fd);
		return false;
	}

	struct wl_shm_pool *pool = wl_shm_create_pool(wl->shm, fd, (int32_t)bytes);
	close(fd);
	if (!pool) {
		munmap(mem, bytes);
		return false;
	}
	struct wl_buffer *buf = wl_shm_pool_create_buffer(
		pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	if (!buf) {
		munmap(mem, bytes);
		return false;
	}

	wl_buffer_add_listener(buf, &buf_listener, s);
	s->buffer = buf;
	s->pixels = (uint32_t *)mem;
	s->bytes = bytes;
	s->w = w;
	s->h = h;
	s->busy = false;
	s->destroy_on_release = false;
	return true;
}

static void update_phys_size(struct kimv_wl *wl) {
	int lw = wl->logical_w > 0 ? wl->logical_w : wl->init_w;
	int lh = wl->logical_h > 0 ? wl->logical_h : wl->init_h;
	int pw = (lw * wl->scale_120 + 60) / 120;
	int ph = (lh * wl->scale_120 + 60) / 120;
	if (pw < 1) pw = 1;
	if (ph < 1) ph = 1;

	bool changed = (pw != wl->phys_w || ph != wl->phys_h);
	wl->phys_w = pw;
	wl->phys_h = ph;

	if (changed) {
		/* Immediately reclaim old oversized SHM slots. */
		for (int i = 0; i < 2; i++) {
			if (!wl->slots[i].buffer)
				continue;
			if (wl->slots[i].busy)
				wl->slots[i].destroy_on_release = true;
			else
				slot_destroy(&wl->slots[i]);
		}
		if (wl->configured && wl->cbs.on_resize)
			wl->cbs.on_resize(wl->ud, wl->phys_w, wl->phys_h, wl->scale_120);
	}
}

/* --- Fractional scale --- */
static void frac_preferred_scale(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale) {
	(void)fs;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (scale >= 60 && scale <= 1200) {
		wl->scale_120 = (int)scale;
		update_phys_size(wl);
	}
}

static const struct wp_fractional_scale_v1_listener frac_listener = {
	.preferred_scale = frac_preferred_scale,
};

/* --- xdg_wm_base / xdg_surface / xdg_toplevel --- */
static void wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
	(void)data;
	xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = wm_base_ping,
};

static void xdg_surf_configure(void *data, struct xdg_surface *surf, uint32_t serial) {
	struct kimv_wl *wl = (struct kimv_wl *)data;
	xdg_surface_ack_configure(surf, serial);

	int nw = wl->pending_w > 0 ? wl->pending_w : (wl->logical_w > 0 ? wl->logical_w : wl->init_w);
	int nh = wl->pending_h > 0 ? wl->pending_h : (wl->logical_h > 0 ? wl->logical_h : wl->init_h);
	bool size_changed = (nw != wl->logical_w || nh != wl->logical_h);
	wl->logical_w = nw;
	wl->logical_h = nh;
	wl->fullscreen = wl->pending_fs;

	bool first = !wl->configured;
	wl->configured = true;
	update_phys_size(wl);
	if (first || size_changed) {
		if (wl->cbs.on_resize)
			wl->cbs.on_resize(wl->ud, wl->phys_w, wl->phys_h, wl->scale_120);
	}
}

static const struct xdg_surface_listener xdg_surf_listener = {
	.configure = xdg_surf_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *tl,
                               int32_t width, int32_t height, struct wl_array *states) {
	(void)tl;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	wl->pending_w = width;
	wl->pending_h = height;
	wl->pending_fs = false;
	uint32_t *st;
	wl_array_for_each(st, states) {
		if (*st == XDG_TOPLEVEL_STATE_FULLSCREEN)
			wl->pending_fs = true;
	}
}

static void toplevel_close(void *data, struct xdg_toplevel *tl) {
	(void)tl;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (wl->cbs.on_close)
		wl->cbs.on_close(wl->ud);
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *tl,
                                      int32_t w, int32_t h) {
	(void)data; (void)tl; (void)w; (void)h;
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *tl,
                                     struct wl_array *caps) {
	(void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
	.configure_bounds = toplevel_configure_bounds,
	.wm_capabilities = toplevel_wm_capabilities,
};

/* --- Keyboard --- */
static void dispatch_keycode(struct kimv_wl *wl, uint32_t keycode) {
	if (!wl->xkb_state || !wl->cbs.on_key)
		return;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(wl->xkb_state, keycode);
	uint32_t utf32 = xkb_state_key_get_utf32(wl->xkb_state, keycode);
	bool ctrl  = xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
	bool alt   = xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
	bool shift = xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
	wl->cbs.on_key(wl->ud, sym, utf32, ctrl, alt, shift);
}

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t fmt, int32_t fd, uint32_t size) {
	(void)kb;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return;
	if (wl->xkb_state)  xkb_state_unref(wl->xkb_state);
	if (wl->xkb_keymap) xkb_keymap_unref(wl->xkb_keymap);
	wl->xkb_keymap = xkb_keymap_new_from_string(
		wl->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (wl->xkb_keymap)
		wl->xkb_state = xkb_state_new(wl->xkb_keymap);
	else
		wl->xkb_state = NULL;
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surf, struct wl_array *keys) {
	(void)data; (void)kb; (void)serial; (void)surf; (void)keys;
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surf) {
	(void)kb; (void)serial; (void)surf;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	wl->repeating = false;
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time, uint32_t key, uint32_t state) {
	(void)kb; (void)serial; (void)time;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	uint32_t kc = key + 8;
	if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		dispatch_keycode(wl, kc);
		if (wl->xkb_keymap && xkb_keymap_key_repeats(wl->xkb_keymap, kc) && wl->repeat_rate > 0) {
			wl->repeating = true;
			wl->repeat_keycode = kc;
			wl->next_repeat_ns = now_ns() + (int64_t)wl->repeat_delay * 1000000LL;
		} else {
			wl->repeating = false;
		}
	} else if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
		if (wl->repeating && wl->repeat_keycode == kc)
			wl->repeating = false;
	}
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
	(void)kb; (void)serial;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (wl->xkb_state)
		xkb_state_update_mask(wl->xkb_state, depressed, latched, locked, 0, 0, group);
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
	(void)kb;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	wl->repeat_rate = rate;
	wl->repeat_delay = delay > 0 ? delay : 300;
}

static const struct wl_keyboard_listener kb_listener = {
	.keymap = kb_keymap,
	.enter = kb_enter,
	.leave = kb_leave,
	.key = kb_key,
	.modifiers = kb_modifiers,
	.repeat_info = kb_repeat_info,
};

/* --- Cursor --- */
static void set_cursor_shape(struct kimv_wl *wl, bool grabbing) {
	if (!wl->pointer || wl->ptr_enter_serial == 0)
		return;
	if (wl->cursor_shape_mgr) {
		if (!wl->cursor_shape_dev)
			wl->cursor_shape_dev = wp_cursor_shape_manager_v1_get_pointer(
				wl->cursor_shape_mgr, wl->pointer);
		if (wl->cursor_shape_dev) {
			enum wp_cursor_shape_device_v1_shape shape = grabbing
				? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING
				: WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
			wp_cursor_shape_device_v1_set_shape(
				wl->cursor_shape_dev, wl->ptr_enter_serial, shape);
			return;
		}
	}
	/* Fallback for compositors without wp_cursor_shape_manager_v1. */
	if (!wl->cursor_theme && wl->shm)
		wl->cursor_theme = wl_cursor_theme_load(NULL, 24, wl->shm);
	if (!wl->cursor_surface && wl->compositor)
		wl->cursor_surface = wl_compositor_create_surface(wl->compositor);
	if (!wl->cursor_theme || !wl->cursor_surface)
		return;
	struct wl_cursor *cur = wl_cursor_theme_get_cursor(
		wl->cursor_theme, grabbing ? "grabbing" : "left_ptr");
	if (!cur)
		cur = wl_cursor_theme_get_cursor(wl->cursor_theme, "left_ptr");
	if (!cur || cur->image_count == 0)
		return;
	struct wl_cursor_image *img = cur->images[0];
	struct wl_buffer *buf = wl_cursor_image_get_buffer(img);
	if (!buf)
		return;
	wl_pointer_set_cursor(wl->pointer, wl->ptr_enter_serial, wl->cursor_surface,
	                      (int32_t)img->hotspot_x, (int32_t)img->hotspot_y);
	wl_surface_attach(wl->cursor_surface, buf, 0, 0);
	wl_surface_damage_buffer(wl->cursor_surface, 0, 0,
	                         (int32_t)img->width, (int32_t)img->height);
	wl_surface_commit(wl->cursor_surface);
}

/* --- Pointer --- */
static void ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy) {
	(void)ptr; (void)surf;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	wl->ptr_enter_serial = serial;
	wl->ptr_x = wl_fixed_to_double(sx);
	wl->ptr_y = wl_fixed_to_double(sy);
	set_cursor_shape(wl, wl->dragging);
}

static void ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *surf) {
	(void)ptr; (void)serial; (void)surf;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	wl->dragging = false;
	wl->ptr_enter_serial = 0;
}

static void ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
	(void)ptr; (void)time;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	double nx = wl_fixed_to_double(sx);
	double ny = wl_fixed_to_double(sy);
	if (wl->dragging && wl->cbs.on_pointer_drag) {
		double scale = (double)wl->scale_120 / 120.0;
		wl->cbs.on_pointer_drag(wl->ud, (nx - wl->ptr_x) * scale, (ny - wl->ptr_y) * scale);
	}
	wl->ptr_x = nx;
	wl->ptr_y = ny;
}

static void ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
	(void)ptr; (void)serial; (void)time;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (button == BTN_LEFT) {
		wl->dragging = (state == WL_POINTER_BUTTON_STATE_PRESSED);
		set_cursor_shape(wl, wl->dragging);
	}
}

static void ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                     uint32_t axis, wl_fixed_t value) {
	(void)ptr; (void)time;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL && wl->cbs.on_pointer_scroll) {
		double v = wl_fixed_to_double(value);
		double scale = (double)wl->scale_120 / 120.0;
		/* Standard Wayland discrete wheel notch is ~15.0; proportional for smooth scroll. */
		double steps = -v / 15.0;
		if (steps > 1.5) steps = 1.5;
		else if (steps < -1.5) steps = -1.5;
		if (steps != 0.0)
			wl->cbs.on_pointer_scroll(wl->ud, steps, wl->ptr_x * scale, wl->ptr_y * scale);
	}
}

static void ptr_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void ptr_axis_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void ptr_axis_rel_dir(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) { (void)d; (void)p; (void)a; (void)dir; }

static const struct wl_pointer_listener ptr_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
	.frame = ptr_frame,
	.axis_source = ptr_axis_source,
	.axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete,
	.axis_value120 = ptr_axis_value120,
	.axis_relative_direction = ptr_axis_rel_dir,
};

/* --- Seat --- */
static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !wl->keyboard) {
		wl->keyboard = wl_seat_get_keyboard(seat);
		wl_keyboard_add_listener(wl->keyboard, &kb_listener, wl);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && wl->keyboard) {
		wl_keyboard_destroy(wl->keyboard);
		wl->keyboard = NULL;
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !wl->pointer) {
		wl->pointer = wl_seat_get_pointer(seat);
		wl_pointer_add_listener(wl->pointer, &ptr_listener, wl);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && wl->pointer) {
		if (wl->cursor_shape_dev) {
			wp_cursor_shape_device_v1_destroy(wl->cursor_shape_dev);
			wl->cursor_shape_dev = NULL;
		}
		wl_pointer_destroy(wl->pointer);
		wl->pointer = NULL;
	}
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
	(void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

/* --- Drag and Drop (wl_data_device) --- */
static void dnd_offer_destroy(struct dnd_offer *o) {
	if (!o)
		return;
	if (o->offer)
		wl_data_offer_destroy(o->offer);
	free(o);
}

static const char *dnd_pick_mime(const struct dnd_offer *o) {
	if (!o) return NULL;
	if (o->has_uri_list)  return "text/uri-list";
	if (o->has_text_utf8) return "text/plain;charset=utf-8";
	if (o->has_text_plain) return "text/plain";
	return NULL;
}

static void offer_mime(void *data, struct wl_data_offer *offer, const char *mime) {
	(void)offer;
	struct dnd_offer *o = (struct dnd_offer *)data;
	if (!o || !mime)
		return;
	if (strcmp(mime, "text/uri-list") == 0)
		o->has_uri_list = true;
	else if (strcmp(mime, "text/plain;charset=utf-8") == 0)
		o->has_text_utf8 = true;
	else if (strcmp(mime, "text/plain") == 0)
		o->has_text_plain = true;
}

static void offer_source_actions(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static void offer_action(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }

static const struct wl_data_offer_listener offer_listener = {
	.offer = offer_mime,
	.source_actions = offer_source_actions,
	.action = offer_action,
};

static void ddev_data_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *offer) {
	(void)data; (void)dev;
	struct dnd_offer *o = calloc(1, sizeof(*o));
	if (!o) {
		wl_data_offer_destroy(offer);
		return;
	}
	o->offer = offer;
	wl_data_offer_add_listener(offer, &offer_listener, o);
}

static void ddev_enter(void *data, struct wl_data_device *dev, uint32_t serial,
                       struct wl_surface *surf, wl_fixed_t x, wl_fixed_t y,
                       struct wl_data_offer *offer) {
	(void)dev; (void)surf; (void)x; (void)y;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (wl->dnd_offer) {
		dnd_offer_destroy(wl->dnd_offer);
		wl->dnd_offer = NULL;
	}
	if (!offer)
		return;
	struct dnd_offer *o = (struct dnd_offer *)wl_data_offer_get_user_data(offer);
	wl->dnd_offer = o;
	wl->dnd_serial = serial;
	const char *mime = dnd_pick_mime(o);
	wl_data_offer_accept(offer, serial, mime);
	if (wl->data_dev_mgr_ver >= 3) {
		uint32_t acts = mime ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : 0;
		wl_data_offer_set_actions(offer, acts, acts);
	}
}

static void ddev_leave(void *data, struct wl_data_device *dev) {
	(void)dev;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (wl->dnd_offer) {
		dnd_offer_destroy(wl->dnd_offer);
		wl->dnd_offer = NULL;
	}
}

static void ddev_motion(void *data, struct wl_data_device *dev, uint32_t time,
                        wl_fixed_t x, wl_fixed_t y) {
	(void)dev; (void)time; (void)x; (void)y;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (!wl->dnd_offer)
		return;
	const char *mime = dnd_pick_mime(wl->dnd_offer);
	wl_data_offer_accept(wl->dnd_offer->offer, wl->dnd_serial, mime);
}

static void ddev_drop(void *data, struct wl_data_device *dev) {
	(void)dev;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	struct dnd_offer *o = wl->dnd_offer;
	wl->dnd_offer = NULL;
	if (!o)
		return;

	const char *mime = dnd_pick_mime(o);
	if (!mime) {
		dnd_offer_destroy(o);
		return;
	}

	int fds[2];
	if (pipe2(fds, O_CLOEXEC) != 0) {
		dnd_offer_destroy(o);
		return;
	}
	wl_data_offer_receive(o->offer, mime, fds[1]);
	close(fds[1]);
	wl_display_flush(wl->display);

	size_t cap = 4096, len = 0;
	char *buf = malloc(cap);
	if (buf) {
		struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
		while (len < 262144 && poll(&pfd, 1, 500) > 0 && (pfd.revents & POLLIN)) {
			if (len + 4096 > cap) {
				size_t ncap = cap * 2;
				char *nb = realloc(buf, ncap);
				if (!nb) break;
				buf = nb;
				cap = ncap;
			}
			ssize_t n = read(fds[0], buf + len, cap - len);
			if (n <= 0) break;
			len += (size_t)n;
		}
	}
	close(fds[0]);

	if (wl->data_dev_mgr_ver >= 3)
		wl_data_offer_finish(o->offer);
	dnd_offer_destroy(o);

	if (buf && len > 0 && wl->cbs.on_drop)
		wl->cbs.on_drop(wl->ud, buf, len);
	free(buf);
}

static void ddev_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *offer) {
	(void)data; (void)dev;
	if (!offer)
		return;
	struct dnd_offer *o = (struct dnd_offer *)wl_data_offer_get_user_data(offer);
	dnd_offer_destroy(o);
}

static const struct wl_data_device_listener ddev_listener = {
	.data_offer = ddev_data_offer,
	.enter = ddev_enter,
	.leave = ddev_leave,
	.motion = ddev_motion,
	.drop = ddev_drop,
	.selection = ddev_selection,
};

static void ensure_data_device(struct kimv_wl *wl) {
	if (!wl->enable_dnd || wl->data_device || !wl->data_dev_mgr || !wl->seat)
		return;
	wl->data_device = wl_data_device_manager_get_data_device(wl->data_dev_mgr, wl->seat);
	if (wl->data_device)
		wl_data_device_add_listener(wl->data_device, &ddev_listener, wl);
}

/* --- Registry --- */
static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version) {
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		uint32_t v = version < 4 ? version : 4;
		wl->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
	} else if (strcmp(iface, wl_shm_interface.name) == 0) {
		wl->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
		uint32_t v = version < 2 ? version : 2;
		wl->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, v);
		xdg_wm_base_add_listener(wl->wm_base, &wm_base_listener, wl);
	} else if (strcmp(iface, wl_seat_interface.name) == 0) {
		uint32_t v = version < 5 ? version : 5;
		wl->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
		wl_seat_add_listener(wl->seat, &seat_listener, wl);
		ensure_data_device(wl);
	} else if (strcmp(iface, wl_data_device_manager_interface.name) == 0 && wl->enable_dnd) {
		uint32_t v = version < 3 ? version : 3;
		wl->data_dev_mgr_ver = v;
		wl->data_dev_mgr = wl_registry_bind(reg, name, &wl_data_device_manager_interface, v);
		ensure_data_device(wl);
	} else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
		wl->cursor_shape_mgr = wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
	} else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
		wl->deco_mgr = wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
	} else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
		wl->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
	} else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
		wl->frac_mgr = wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
	}
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
	.global = reg_global,
	.global_remove = reg_global_remove,
};

struct kimv_wl *wl_create(const char *app_id, const char *title,
                          int init_w, int init_h, bool fullscreen, bool enable_dnd,
                          const struct kimv_wl_callbacks *cbs, void *ud) {
	struct kimv_wl *wl = calloc(1, sizeof(*wl));
	if (!wl)
		return NULL;
	wl->init_w = init_w > 0 ? init_w : 1280;
	wl->init_h = init_h > 0 ? init_h : 720;
	wl->scale_120 = 120;
	wl->repeat_rate = 25;
	wl->repeat_delay = 300;
	wl->active_slot = -1;
	wl->enable_dnd = enable_dnd;
	if (cbs) wl->cbs = *cbs;
	wl->ud = ud;

	wl->display = wl_display_connect(NULL);
	if (!wl->display) {
		fprintf(stderr, "kimv: failed to connect to Wayland display\n");
		free(wl);
		return NULL;
	}

	wl->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	wl->registry = wl_display_get_registry(wl->display);
	wl_registry_add_listener(wl->registry, &reg_listener, wl);
	wl_display_roundtrip(wl->display);

	if (!wl->compositor || !wl->shm || !wl->wm_base) {
		fprintf(stderr, "kimv: missing required Wayland globals (compositor/shm/xdg_wm_base)\n");
		wl_destroy(wl);
		return NULL;
	}

	wl->surface = wl_compositor_create_surface(wl->compositor);
	wl->xdg_surface = xdg_wm_base_get_xdg_surface(wl->wm_base, wl->surface);
	xdg_surface_add_listener(wl->xdg_surface, &xdg_surf_listener, wl);

	wl->toplevel = xdg_surface_get_toplevel(wl->xdg_surface);
	xdg_toplevel_add_listener(wl->toplevel, &toplevel_listener, wl);
	xdg_toplevel_set_app_id(wl->toplevel, app_id && app_id[0] ? app_id : "kimv");
	xdg_toplevel_set_title(wl->toplevel, title && title[0] ? title : "kimv");

	if (wl->deco_mgr) {
		wl->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(wl->deco_mgr, wl->toplevel);
		zxdg_toplevel_decoration_v1_set_mode(wl->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	if (wl->viewporter && wl->frac_mgr) {
		wl->viewport = wp_viewporter_get_viewport(wl->viewporter, wl->surface);
		wl->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(wl->frac_mgr, wl->surface);
		wp_fractional_scale_v1_add_listener(wl->frac_scale, &frac_listener, wl);
	}
	if (fullscreen)
		xdg_toplevel_set_fullscreen(wl->toplevel, NULL);

	wl_surface_commit(wl->surface);
	wl_display_roundtrip(wl->display);
	return wl;
}

void wl_destroy(struct kimv_wl *wl) {
	if (!wl)
		return;
	for (int i = 0; i < 2; i++)
		slot_destroy(&wl->slots[i]);
	if (wl->frame_cb)         wl_callback_destroy(wl->frame_cb);
	if (wl->dnd_offer)        dnd_offer_destroy(wl->dnd_offer);
	if (wl->data_device)      wl_data_device_destroy(wl->data_device);
	if (wl->data_dev_mgr)     wl_data_device_manager_destroy(wl->data_dev_mgr);
	if (wl->cursor_shape_dev) wp_cursor_shape_device_v1_destroy(wl->cursor_shape_dev);
	if (wl->cursor_shape_mgr) wp_cursor_shape_manager_v1_destroy(wl->cursor_shape_mgr);
	if (wl->cursor_surface)   wl_surface_destroy(wl->cursor_surface);
	if (wl->cursor_theme)     wl_cursor_theme_destroy(wl->cursor_theme);
	if (wl->frac_scale) wp_fractional_scale_v1_destroy(wl->frac_scale);
	if (wl->viewport)   wp_viewport_destroy(wl->viewport);
	if (wl->deco)       zxdg_toplevel_decoration_v1_destroy(wl->deco);
	if (wl->toplevel)   xdg_toplevel_destroy(wl->toplevel);
	if (wl->xdg_surface) xdg_surface_destroy(wl->xdg_surface);
	if (wl->surface)    wl_surface_destroy(wl->surface);
	if (wl->keyboard)   wl_keyboard_destroy(wl->keyboard);
	if (wl->pointer)    wl_pointer_destroy(wl->pointer);
	if (wl->seat)       wl_seat_destroy(wl->seat);
	if (wl->frac_mgr)   wp_fractional_scale_manager_v1_destroy(wl->frac_mgr);
	if (wl->viewporter) wp_viewporter_destroy(wl->viewporter);
	if (wl->deco_mgr)   zxdg_decoration_manager_v1_destroy(wl->deco_mgr);
	if (wl->wm_base)    xdg_wm_base_destroy(wl->wm_base);
	if (wl->shm)        wl_shm_destroy(wl->shm);
	if (wl->compositor) wl_compositor_destroy(wl->compositor);
	if (wl->registry)   wl_registry_destroy(wl->registry);
	if (wl->xkb_state)  xkb_state_unref(wl->xkb_state);
	if (wl->xkb_keymap) xkb_keymap_unref(wl->xkb_keymap);
	if (wl->xkb_ctx)    xkb_context_unref(wl->xkb_ctx);
	if (wl->display)    wl_display_disconnect(wl->display);
	free(wl);
}

int  wl_get_fd(struct kimv_wl *wl)         { return wl_display_get_fd(wl->display); }
bool wl_is_configured(const struct kimv_wl *wl) { return wl->configured; }
bool wl_can_draw(const struct kimv_wl *wl) {
	return wl->configured && !wl->frame_pending && (!wl->slots[0].busy || !wl->slots[1].busy);
}
int  wl_phys_width(const struct kimv_wl *wl)    { return wl->phys_w; }
int  wl_phys_height(const struct kimv_wl *wl)   { return wl->phys_h; }
int  wl_scale_120(const struct kimv_wl *wl)     { return wl->scale_120; }
bool wl_is_fullscreen(const struct kimv_wl *wl) { return wl->fullscreen; }

void wl_set_title(struct kimv_wl *wl, const char *title) {
	if (wl && wl->toplevel && title)
		xdg_toplevel_set_title(wl->toplevel, title);
}

void wl_set_fullscreen(struct kimv_wl *wl, bool fs) {
	if (!wl || !wl->toplevel)
		return;
	if (fs)
		xdg_toplevel_set_fullscreen(wl->toplevel, NULL);
	else
		xdg_toplevel_unset_fullscreen(wl->toplevel);
}

uint32_t *wl_begin_frame(struct kimv_wl *wl, int *out_w, int *out_h) {
	if (!wl || !wl->configured || wl->phys_w <= 0 || wl->phys_h <= 0)
		return NULL;
	/* Lazy 2-slot allocation: only allocate slot 1 if slot 0 is still busy. */
	int idx = -1;
	if (!wl->slots[0].busy) idx = 0;
	else if (!wl->slots[1].busy) idx = 1;
	if (idx < 0)
		return NULL;

	if (!slot_ensure(wl, &wl->slots[idx], wl->phys_w, wl->phys_h))
		return NULL;

	wl->active_slot = idx;
	*out_w = wl->phys_w;
	*out_h = wl->phys_h;
	return wl->slots[idx].pixels;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
	(void)time;
	struct kimv_wl *wl = (struct kimv_wl *)data;
	if (wl->frame_cb == cb)
		wl->frame_cb = NULL;
	wl_callback_destroy(cb);
	wl->frame_pending = false;
}

static const struct wl_callback_listener frame_cb_listener = {
	.done = frame_done,
};

void wl_end_frame(struct kimv_wl *wl) {
	if (!wl || wl->active_slot < 0)
		return;
	struct shm_slot *s = &wl->slots[wl->active_slot];
	wl->active_slot = -1;
	s->busy = true;

	if (wl->viewport && wl->logical_w > 0 && wl->logical_h > 0)
		wp_viewport_set_destination(wl->viewport, wl->logical_w, wl->logical_h);

	if (wl->frame_cb) {
		wl_callback_destroy(wl->frame_cb);
		wl->frame_cb = NULL;
	}
	wl->frame_cb = wl_surface_frame(wl->surface);
	wl_callback_add_listener(wl->frame_cb, &frame_cb_listener, wl);
	wl->frame_pending = true;

	wl_surface_attach(wl->surface, s->buffer, 0, 0);
	wl_surface_damage_buffer(wl->surface, 0, 0, s->w, s->h);
	wl_surface_commit(wl->surface);
}

bool wl_prepare_read(struct kimv_wl *wl) {
	while (wl_display_prepare_read(wl->display) != 0) {
		if (wl_display_dispatch_pending(wl->display) < 0)
			return false;
	}
	while (wl_display_flush(wl->display) < 0) {
		if (errno == EAGAIN)
			break;
		wl_display_cancel_read(wl->display);
		return false;
	}
	return true;
}

bool wl_finish_read(struct kimv_wl *wl, bool readable) {
	if (readable) {
		if (wl_display_read_events(wl->display) < 0)
			return false;
		return wl_display_dispatch_pending(wl->display) >= 0;
	}
	wl_display_cancel_read(wl->display);
	return true;
}

int wl_next_repeat_ms(struct kimv_wl *wl) {
	if (!wl->repeating || wl->repeat_rate <= 0)
		return -1;
	int64_t diff = wl->next_repeat_ns - now_ns();
	if (diff <= 0)
		return 0;
	return (int)((diff + 999999LL) / 1000000LL);
}

void wl_process_repeat(struct kimv_wl *wl) {
	if (!wl->repeating || wl->repeat_rate <= 0)
		return;
	int64_t now = now_ns();
	if (now >= wl->next_repeat_ns) {
		dispatch_keycode(wl, wl->repeat_keycode);
		int64_t period_ns = 1000000000LL / wl->repeat_rate;
		wl->next_repeat_ns = now + period_ns;
	}
}
