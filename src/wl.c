#include "wl.h"
#include "font.h"
#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

#define MAX_WIN_DIM 16384
#define D(p, fn) do { if (p) fn(p); } while (0)

struct dnd_offer { struct dnd_offer *next; struct wl_data_offer *offer; const char *mime; int prio; };
struct shm_buf {
	struct wl_buffer *buf; uint32_t *pixels; size_t bytes;
	int w, h; uint32_t fmt; bool busy, destroy_on_release;
};
struct bar_key {
	int lw, lh, y, cursor, fscale; uint32_t fg, bg; uint8_t fga, bga; char text[528];
};
struct bar_sub {
	struct wl_surface *surf; struct wl_subsurface *sub; struct wp_viewport *vp;
	struct shm_buf slots[2]; bool attached; struct bar_key key;
};

struct kimv_wl {
	struct wl_display *display; struct wl_registry *registry;
	struct wl_compositor *compositor; struct wl_subcompositor *subcomp; struct wl_shm *shm;
	struct wl_seat *seat; struct wl_keyboard *keyboard; struct wl_pointer *pointer;
	struct xdg_wm_base *wm_base; struct zxdg_decoration_manager_v1 *deco_mgr;
	struct wp_viewporter *viewporter; struct wp_fractional_scale_manager_v1 *frac_mgr;
	struct wp_cursor_shape_manager_v1 *cursor_shape_mgr; struct wp_cursor_shape_device_v1 *cursor_shape_dev;
	struct wl_cursor_theme *cursor_theme; struct wl_surface *cursor_surface;
	struct wl_data_device_manager *data_dev_mgr; struct wl_data_device *data_device;
	struct dnd_offer *offers, *dnd_active;
	uint32_t data_dev_mgr_ver, dnd_serial; bool enable_dnd;

	struct wl_surface *surface, *img_surf;
	struct xdg_surface *xdg_surface; struct xdg_toplevel *toplevel;
	struct zxdg_toplevel_decoration_v1 *deco; struct wp_fractional_scale_v1 *frac_scale;
	struct wp_viewport *parent_vp, *img_vp; struct wl_subsurface *img_sub;
	struct wl_region *empty_reg; struct wl_buffer *img_buf;
	struct shm_buf anim_slots[2], fb_slots[2], bg1x1, checks_buf;
	struct bar_sub ov_bar, cmd_bar;
	uint64_t bound_img_gen; uint32_t last_bg_rgb;
	int last_bg_lw, last_bg_lh, anim_cur;
	bool img_attached, bg_is_1x1, was_cpu_fallback;

	struct xkb_context *xkb_ctx; struct xkb_keymap *xkb_keymap; struct xkb_state *xkb_state;
	struct wl_callback *frame_cb;
	bool frame_pending, configure_pending, need_flush, configured, fullscreen, pending_fs;
	int init_w, init_h, logical_w, logical_h, phys_w, phys_h, pending_w, pending_h, scale_120;
	double ptr_x, ptr_y; uint32_t ptr_enter_serial; bool dragging;
	int repeat_rate, repeat_delay; bool repeating; uint32_t repeat_keycode; int64_t next_repeat_ns;
	struct kimv_wl_callbacks cbs; void *ud;
};

static int64_t now_ns(void) {
	struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
static inline int clamp_dim(int d, int fb) {
	if (d <= 0) d = fb;
	return d < 1 ? 1 : (d > MAX_WIN_DIM ? MAX_WIN_DIM : d);
}

static void shm_destroy(struct shm_buf *s) {
	D(s->buf, wl_buffer_destroy); s->buf = NULL;
	if (s->pixels && s->bytes > 0) { munmap(s->pixels, s->bytes); s->pixels = NULL; }
	s->bytes = 0; s->w = s->h = 0; s->busy = s->destroy_on_release = false;
}
static void shm_release_pair(struct shm_buf slots[2]) {
	for (int i = 0; i < 2; i++) {
		if (!slots[i].buf) continue;
		if (slots[i].busy) slots[i].destroy_on_release = true;
		else shm_destroy(&slots[i]);
	}
}
static void buf_release(void *d, struct wl_buffer *b) {
	(void)b; struct shm_buf *s = (struct shm_buf *)d;
	s->busy = false; if (s->destroy_on_release) shm_destroy(s);
}
static const struct wl_buffer_listener buf_l = { .release = buf_release };

static bool shm_ensure(struct kimv_wl *wl, struct shm_buf *s, int w, int h, uint32_t fmt) {
	if (s->buf && s->w == w && s->h == h && s->fmt == fmt) return true;
	shm_destroy(s);
	if (w <= 0 || h <= 0 || w > MAX_WIN_DIM || h > MAX_WIN_DIM || !wl->shm) return false;
	uint64_t bytes = (uint64_t)w * (uint64_t)h * 4ULL;
	if (bytes == 0 || bytes > (uint64_t)INT32_MAX) return false;
	int fd = memfd_create("kimv-shm", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) { if (fd >= 0) close(fd); return false; }
	void *mem = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) { close(fd); return false; }
	struct wl_shm_pool *pool = wl_shm_create_pool(wl->shm, fd, (int32_t)bytes);
	close(fd);
	if (!pool) { munmap(mem, (size_t)bytes); return false; }
	struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, fmt);
	wl_shm_pool_destroy(pool);
	if (!buf) { munmap(mem, (size_t)bytes); return false; }
	wl_buffer_add_listener(buf, &buf_l, s);
	s->buf = buf; s->pixels = (uint32_t *)mem; s->bytes = (size_t)bytes;
	s->w = w; s->h = h; s->fmt = fmt; s->busy = s->destroy_on_release = false;
	return true;
}

static struct shm_buf *shm_pick(struct kimv_wl *wl, struct shm_buf sl[2], int w, int h, uint32_t fmt) {
	int i = !sl[0].busy ? 0 : (!sl[1].busy ? 1 : -1);
	return (i >= 0 && shm_ensure(wl, &sl[i], w, h, fmt)) ? &sl[i] : NULL;
}

static bool update_phys_size(struct kimv_wl *wl, bool notify) {
	int lw = clamp_dim(wl->logical_w, wl->init_w), lh = clamp_dim(wl->logical_h, wl->init_h);
	int pw = clamp_dim((int)(((int64_t)lw * wl->scale_120 + 60) / 120), 1);
	int ph = clamp_dim((int)(((int64_t)lh * wl->scale_120 + 60) / 120), 1);
	bool chg = (pw != wl->phys_w || ph != wl->phys_h);
	wl->phys_w = pw; wl->phys_h = ph;
	if (chg) {
		shm_release_pair(wl->fb_slots);
		if (notify && wl->configured && wl->cbs.on_resize)
			wl->cbs.on_resize(wl->ud, pw, ph, wl->scale_120);
	}
	return chg;
}

/* --- Fractional scale & xdg-shell --- */
static void frac_cb(void *d, struct wp_fractional_scale_v1 *f, uint32_t s) {
	(void)f; struct kimv_wl *wl = d;
	if (s >= 60 && s <= 1200) { wl->scale_120 = (int)s; update_phys_size(wl, true); }
}
static const struct wp_fractional_scale_v1_listener frac_l = { .preferred_scale = frac_cb };
static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_l = { .ping = wm_ping };
static void xdg_cfg(void *d, struct xdg_surface *sf, uint32_t s) {
	struct kimv_wl *wl = d;
	xdg_surface_ack_configure(sf, s);
	int nw = clamp_dim(wl->pending_w > 0 ? wl->pending_w : wl->logical_w, wl->init_w);
	int nh = clamp_dim(wl->pending_h > 0 ? wl->pending_h : wl->logical_h, wl->init_h);
	bool chg = (nw != wl->logical_w || nh != wl->logical_h) || !wl->configured;
	wl->logical_w = nw; wl->logical_h = nh; wl->fullscreen = wl->pending_fs;
	wl->configured = wl->configure_pending = true;
	if ((update_phys_size(wl, false) || chg) && wl->cbs.on_resize)
		wl->cbs.on_resize(wl->ud, wl->phys_w, wl->phys_h, wl->scale_120);
}
static const struct xdg_surface_listener xdg_surf_l = { .configure = xdg_cfg };
static void tl_cfg(void *d, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *st) {
	(void)tl; struct kimv_wl *wl = d;
	wl->pending_w = w; wl->pending_h = h; wl->pending_fs = false;
	uint32_t *s; wl_array_for_each(s, st) if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN) wl->pending_fs = true;
}
static void tl_close(void *d, struct xdg_toplevel *tl) {
	(void)tl; struct kimv_wl *wl = d; if (wl->cbs.on_close) wl->cbs.on_close(wl->ud);
}
static const struct xdg_toplevel_listener tl_l = { .configure = tl_cfg, .close = tl_close };

/* --- Keyboard --- */
static void dispatch_kc(struct kimv_wl *wl, uint32_t kc) {
	if (!wl->xkb_state || !wl->cbs.on_key) return;
	wl->cbs.on_key(wl->ud, xkb_state_key_get_one_sym(wl->xkb_state, kc), xkb_state_key_get_utf32(wl->xkb_state, kc),
		xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0,
		xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0,
		xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0);
}
static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t sz) {
	(void)k; struct kimv_wl *wl = d;
	if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0); close(fd);
	if (m == MAP_FAILED) return;
	D(wl->xkb_state, xkb_state_unref); D(wl->xkb_keymap, xkb_keymap_unref);
	wl->xkb_keymap = xkb_keymap_new_from_string(wl->xkb_ctx, m, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
	munmap(m, sz);
	wl->xkb_state = wl->xkb_keymap ? xkb_state_new(wl->xkb_keymap) : NULL;
}
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *a) {
	(void)d; (void)k; (void)s; (void)sf; (void)a;
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {
	(void)k; (void)s; (void)sf; ((struct kimv_wl *)d)->repeating = false;
}
static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t st) {
	(void)k; (void)s; (void)t; struct kimv_wl *wl = d; uint32_t kc = key + 8;
	if (st == WL_KEYBOARD_KEY_STATE_PRESSED) {
		dispatch_kc(wl, kc);
		wl->repeating = wl->xkb_keymap && xkb_keymap_key_repeats(wl->xkb_keymap, kc) && wl->repeat_rate > 0;
		if (wl->repeating) { wl->repeat_keycode = kc; wl->next_repeat_ns = now_ns() + (int64_t)wl->repeat_delay * 1000000LL; }
	} else if (st == WL_KEYBOARD_KEY_STATE_RELEASED && wl->repeating && wl->repeat_keycode == kc) {
		wl->repeating = false;
	}
}
static void kb_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dp, uint32_t lt, uint32_t lk, uint32_t g) {
	(void)k; (void)s; struct kimv_wl *wl = d;
	if (wl->xkb_state) xkb_state_update_mask(wl->xkb_state, dp, lt, lk, 0, 0, g);
}
static void kb_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) {
	(void)k; struct kimv_wl *wl = d; wl->repeat_rate = r; wl->repeat_delay = dl > 0 ? dl : 300;
}
static const struct wl_keyboard_listener kb_l = { kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_rep };

/* --- Cursor, Pointer, Seat --- */
static void set_cursor(struct kimv_wl *wl, bool grab) {
	if (!wl->pointer || !wl->ptr_enter_serial) return;
	if (wl->cursor_shape_mgr) {
		if (!wl->cursor_shape_dev)
			wl->cursor_shape_dev = wp_cursor_shape_manager_v1_get_pointer(wl->cursor_shape_mgr, wl->pointer);
		if (wl->cursor_shape_dev) {
			wp_cursor_shape_device_v1_set_shape(wl->cursor_shape_dev, wl->ptr_enter_serial,
				grab ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
			return;
		}
	}
	if (!wl->cursor_theme && wl->shm) wl->cursor_theme = wl_cursor_theme_load(NULL, 24, wl->shm);
	if (!wl->cursor_surface && wl->compositor) wl->cursor_surface = wl_compositor_create_surface(wl->compositor);
	if (!wl->cursor_theme || !wl->cursor_surface) return;
	struct wl_cursor *c = wl_cursor_theme_get_cursor(wl->cursor_theme, grab ? "grabbing" : "left_ptr");
	if (!c) c = wl_cursor_theme_get_cursor(wl->cursor_theme, "left_ptr");
	if (!c || !c->image_count) return;
	struct wl_cursor_image *ci = c->images[0];
	struct wl_buffer *b = wl_cursor_image_get_buffer(ci);
	if (!b) return;
	wl_pointer_set_cursor(wl->pointer, wl->ptr_enter_serial, wl->cursor_surface, (int32_t)ci->hotspot_x, (int32_t)ci->hotspot_y);
	wl_surface_attach(wl->cursor_surface, b, 0, 0);
	wl_surface_damage_buffer(wl->cursor_surface, 0, 0, (int32_t)ci->width, (int32_t)ci->height);
	wl_surface_commit(wl->cursor_surface);
}
static void ptr_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
	(void)p; (void)sf; struct kimv_wl *wl = d;
	wl->ptr_enter_serial = s; wl->ptr_x = wl_fixed_to_double(x); wl->ptr_y = wl_fixed_to_double(y);
	set_cursor(wl, wl->dragging);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) {
	(void)p; (void)s; (void)sf; struct kimv_wl *wl = d; wl->dragging = false; wl->ptr_enter_serial = 0;
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
	(void)p; (void)t; struct kimv_wl *wl = d; double nx = wl_fixed_to_double(x), ny = wl_fixed_to_double(y);
	if (wl->dragging && wl->cbs.on_pointer_drag) {
		double sc = (double)wl->scale_120 / 120.0;
		wl->cbs.on_pointer_drag(wl->ud, (nx - wl->ptr_x) * sc, (ny - wl->ptr_y) * sc);
	}
	wl->ptr_x = nx; wl->ptr_y = ny;
}
static void ptr_btn(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st) {
	(void)p; (void)s; (void)t; struct kimv_wl *wl = d;
	if (b == BTN_LEFT) { wl->dragging = (st == WL_POINTER_BUTTON_STATE_PRESSED); set_cursor(wl, wl->dragging); }
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t ax, wl_fixed_t val) {
	(void)p; (void)t; struct kimv_wl *wl = d;
	if (ax != WL_POINTER_AXIS_VERTICAL_SCROLL || !wl->cbs.on_pointer_scroll) return;
	double st = -wl_fixed_to_double(val) / 15.0;
	if (st > 1.5) st = 1.5; else if (st < -1.5) st = -1.5;
	if (st != 0.0) { double sc = (double)wl->scale_120 / 120.0; wl->cbs.on_pointer_scroll(wl->ud, st, wl->ptr_x * sc, wl->ptr_y * sc); }
}
static const struct wl_pointer_listener ptr_l = {
	.enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_btn, .axis = ptr_axis,
};

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
	struct kimv_wl *wl = d;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !wl->keyboard) {
		wl->keyboard = wl_seat_get_keyboard(seat); wl_keyboard_add_listener(wl->keyboard, &kb_l, wl);
	} else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && wl->keyboard) {
		wl_keyboard_destroy(wl->keyboard); wl->keyboard = NULL; wl->repeating = false;
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !wl->pointer) {
		wl->pointer = wl_seat_get_pointer(seat); wl_pointer_add_listener(wl->pointer, &ptr_l, wl);
	} else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && wl->pointer) {
		D(wl->cursor_shape_dev, wp_cursor_shape_device_v1_destroy); wl->cursor_shape_dev = NULL;
		wl_pointer_destroy(wl->pointer); wl->pointer = NULL; wl->dragging = false; wl->ptr_enter_serial = 0;
	}
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = { seat_caps, seat_name };

/* --- Drag and Drop (tracked offer list, EINTR-safe read) --- */
static void offer_destroy(struct kimv_wl *wl, struct dnd_offer *o) {
	if (!o) return;
	for (struct dnd_offer **pp = &wl->offers; *pp; pp = &(*pp)->next) if (*pp == o) { *pp = o->next; break; }
	if (wl->dnd_active == o) wl->dnd_active = NULL;
	D(o->offer, wl_data_offer_destroy); free(o);
}
static void offer_mime(void *d, struct wl_data_offer *off, const char *m) {
	(void)off; struct dnd_offer *o = d;
	if (!o || !m) return;
	int p = !strcmp(m, "text/uri-list") ? 3 : !strcmp(m, "text/plain;charset=utf-8") ? 2 : !strcmp(m, "text/plain") ? 1 : 0;
	if (p > o->prio) { o->prio = p; o->mime = p == 3 ? "text/uri-list" : p == 2 ? "text/plain;charset=utf-8" : "text/plain"; }
}
static void onop(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_l = { offer_mime, onop, onop };
static void dd_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *off) {
	(void)dev; struct kimv_wl *wl = d;
	struct dnd_offer *o = calloc(1, sizeof(*o));
	if (!o) { wl_data_offer_destroy(off); return; }
	o->offer = off; o->next = wl->offers; wl->offers = o;
	wl_data_offer_add_listener(off, &offer_l, o);
}
static void dd_enter(void *d, struct wl_data_device *dev, uint32_t ser, struct wl_surface *sf,
                     wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *off) {
	(void)dev; (void)sf; (void)x; (void)y; struct kimv_wl *wl = d;
	offer_destroy(wl, wl->dnd_active);
	if (!off) return;
	struct dnd_offer *o = wl_data_offer_get_user_data(off);
	wl->dnd_active = o; wl->dnd_serial = ser;
	wl_data_offer_accept(off, ser, o->mime);
	if (wl->data_dev_mgr_ver >= 3) {
		uint32_t a = o->mime ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : 0;
		wl_data_offer_set_actions(off, a, a);
	}
}
static void dd_leave(void *d, struct wl_data_device *dev) { (void)dev; offer_destroy(d, ((struct kimv_wl *)d)->dnd_active); }
static void dd_motion(void *d, struct wl_data_device *dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
	(void)dev; (void)t; (void)x; (void)y; struct kimv_wl *wl = d;
	if (wl->dnd_active) wl_data_offer_accept(wl->dnd_active->offer, wl->dnd_serial, wl->dnd_active->mime);
}
static void dd_drop(void *d, struct wl_data_device *dev) {
	(void)dev; struct kimv_wl *wl = d; struct dnd_offer *o = wl->dnd_active;
	int fds[2];
	if (!o || !o->mime || pipe2(fds, O_CLOEXEC) != 0) { offer_destroy(wl, o); return; }
	wl_data_offer_receive(o->offer, o->mime, fds[1]); close(fds[1]);
	wl_display_flush(wl->display);
	size_t cap = 4096, len = 0; char *buf = malloc(cap);
	int64_t end = now_ns() + 500000000LL;
	while (buf && len < 262144) {
		int rem = (int)((end - now_ns()) / 1000000LL);
		if (rem <= 0) break;
		struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
		int pr = poll(&pfd, 1, rem);
		if (pr < 0 && errno == EINTR) continue;
		if (pr <= 0 || !(pfd.revents & POLLIN)) break;
		if (len + 4096 > cap) { char *nb = realloc(buf, cap * 2); if (!nb) break; buf = nb; cap *= 2; }
		ssize_t n = read(fds[0], buf + len, cap - len);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;
		len += (size_t)n;
	}
	close(fds[0]);
	if (wl->data_dev_mgr_ver >= 3) wl_data_offer_finish(o->offer);
	offer_destroy(wl, o);
	if (buf && len > 0 && wl->cbs.on_drop) wl->cbs.on_drop(wl->ud, buf, len);
	free(buf);
}
static void dd_sel(void *d, struct wl_data_device *dev, struct wl_data_offer *off) {
	(void)dev; if (off) offer_destroy(d, wl_data_offer_get_user_data(off));
}
static const struct wl_data_device_listener dd_l = { dd_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_sel };

static void ensure_dnd(struct kimv_wl *wl) {
	if (!wl->enable_dnd || wl->data_device || !wl->data_dev_mgr || !wl->seat) return;
	wl->data_device = wl_data_device_manager_get_data_device(wl->data_dev_mgr, wl->seat);
	if (wl->data_device) wl_data_device_add_listener(wl->data_device, &dd_l, wl);
}

/* --- Registry & Lifecycle --- */
static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
	struct kimv_wl *wl = d;
#define BIND(ifn, mv, dst) if (!strcmp(iface, ifn.name)) dst = wl_registry_bind(reg, name, &ifn, ver < (mv) ? ver : (mv))
	BIND(wl_compositor_interface, 4, wl->compositor);
	else BIND(wl_subcompositor_interface, 1, wl->subcomp);
	else BIND(wl_shm_interface, 1, wl->shm);
	else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wl->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, ver < 2 ? ver : 2);
		xdg_wm_base_add_listener(wl->wm_base, &wm_l, wl);
	} else if (!strcmp(iface, wl_seat_interface.name)) {
		wl->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 4 ? ver : 4);
		wl_seat_add_listener(wl->seat, &seat_l, wl);
		ensure_dnd(wl);
	}
	else if (!strcmp(iface, wl_data_device_manager_interface.name) && wl->enable_dnd) {
		wl->data_dev_mgr_ver = ver < 3 ? ver : 3;
		wl->data_dev_mgr = wl_registry_bind(reg, name, &wl_data_device_manager_interface, wl->data_dev_mgr_ver);
		ensure_dnd(wl);
	}
	else BIND(wp_cursor_shape_manager_v1_interface, 1, wl->cursor_shape_mgr);
	else BIND(zxdg_decoration_manager_v1_interface, 1, wl->deco_mgr);
	else BIND(wp_viewporter_interface, 1, wl->viewporter);
	else BIND(wp_fractional_scale_manager_v1_interface, 1, wl->frac_mgr);
#undef BIND
}
static void reg_rem(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { reg_global, reg_rem };

static void bar_init(struct kimv_wl *wl, struct bar_sub *b, struct wl_surface *above) {
	b->surf = wl_compositor_create_surface(wl->compositor);
	wl_surface_set_input_region(b->surf, wl->empty_reg);
	b->sub = wl_subcompositor_get_subsurface(wl->subcomp, b->surf, wl->surface);
	wl_subsurface_set_sync(b->sub);
	wl_subsurface_place_above(b->sub, above);
	b->vp = wp_viewporter_get_viewport(wl->viewporter, b->surf);
}
static void bar_detach(struct bar_sub *b) {
	if (!b->surf) return;
	if (b->attached) { wl_surface_attach(b->surf, NULL, 0, 0); wl_surface_commit(b->surf); b->attached = false; }
	shm_release_pair(b->slots);
	memset(&b->key, 0, sizeof(b->key));
}

struct kimv_wl *wl_create(const char *app_id, const char *title, int init_w, int init_h,
                          bool fullscreen, bool enable_dnd,
                          const struct kimv_wl_callbacks *cbs, void *ud) {
	struct kimv_wl *wl = calloc(1, sizeof(*wl));
	if (!wl) return NULL;
	wl->init_w = clamp_dim(init_w, 1280); wl->init_h = clamp_dim(init_h, 720);
	wl->scale_120 = 120; wl->repeat_rate = 25; wl->repeat_delay = 300;
	wl->enable_dnd = enable_dnd; if (cbs) wl->cbs = *cbs; wl->ud = ud;

	wl->display = wl_display_connect(NULL);
	if (!wl->display) { fprintf(stderr, "kimv: failed to connect to Wayland display\n"); free(wl); return NULL; }
	wl->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	wl->registry = wl_display_get_registry(wl->display);
	wl_registry_add_listener(wl->registry, &reg_l, wl);
	wl_display_roundtrip(wl->display);
	if (!wl->compositor || !wl->shm || !wl->wm_base) {
		fprintf(stderr, "kimv: missing required Wayland globals\n"); wl_destroy(wl); return NULL;
	}

	wl->surface = wl_compositor_create_surface(wl->compositor);
	wl->xdg_surface = xdg_wm_base_get_xdg_surface(wl->wm_base, wl->surface);
	xdg_surface_add_listener(wl->xdg_surface, &xdg_surf_l, wl);
	wl->toplevel = xdg_surface_get_toplevel(wl->xdg_surface);
	xdg_toplevel_add_listener(wl->toplevel, &tl_l, wl);
	xdg_toplevel_set_app_id(wl->toplevel, app_id && app_id[0] ? app_id : "kimv");
	xdg_toplevel_set_title(wl->toplevel, title && title[0] ? title : "kimv");
	if (wl->deco_mgr) {
		wl->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(wl->deco_mgr, wl->toplevel);
		zxdg_toplevel_decoration_v1_set_mode(wl->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}
	if (wl->viewporter) wl->parent_vp = wp_viewporter_get_viewport(wl->viewporter, wl->surface);
	if (wl->frac_mgr) {
		wl->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(wl->frac_mgr, wl->surface);
		wp_fractional_scale_v1_add_listener(wl->frac_scale, &frac_l, wl);
	}
	if (wl->subcomp && wl->viewporter) {
		wl->empty_reg = wl_compositor_create_region(wl->compositor);
		wl->img_surf = wl_compositor_create_surface(wl->compositor);
		wl_surface_set_input_region(wl->img_surf, wl->empty_reg);
		wl->img_sub = wl_subcompositor_get_subsurface(wl->subcomp, wl->img_surf, wl->surface);
		wl_subsurface_set_sync(wl->img_sub);
		wl->img_vp = wp_viewporter_get_viewport(wl->viewporter, wl->img_surf);
		bar_init(wl, &wl->ov_bar, wl->img_surf);
		bar_init(wl, &wl->cmd_bar, wl->ov_bar.surf);
	}
	if (fullscreen) xdg_toplevel_set_fullscreen(wl->toplevel, NULL);
	wl_surface_commit(wl->surface);
	wl_display_roundtrip(wl->display);
	return wl;
}

void wl_destroy(struct kimv_wl *wl) {
	if (!wl) return;
	D(wl->img_buf, wl_buffer_destroy);
	shm_destroy(&wl->anim_slots[0]); shm_destroy(&wl->anim_slots[1]);
	shm_destroy(&wl->fb_slots[0]); shm_destroy(&wl->fb_slots[1]);
	shm_destroy(&wl->bg1x1); shm_destroy(&wl->checks_buf);
	struct bar_sub *bars[2] = { &wl->cmd_bar, &wl->ov_bar };
	for (int i = 0; i < 2; i++) {
		shm_destroy(&bars[i]->slots[0]); shm_destroy(&bars[i]->slots[1]);
		D(bars[i]->vp, wp_viewport_destroy); D(bars[i]->sub, wl_subsurface_destroy); D(bars[i]->surf, wl_surface_destroy);
	}
	while (wl->offers) offer_destroy(wl, wl->offers);
	D(wl->img_vp, wp_viewport_destroy); D(wl->img_sub, wl_subsurface_destroy); D(wl->img_surf, wl_surface_destroy);
	D(wl->empty_reg, wl_region_destroy); D(wl->frame_cb, wl_callback_destroy);
	D(wl->data_device, wl_data_device_destroy); D(wl->data_dev_mgr, wl_data_device_manager_destroy);
	D(wl->cursor_shape_dev, wp_cursor_shape_device_v1_destroy); D(wl->cursor_shape_mgr, wp_cursor_shape_manager_v1_destroy);
	D(wl->cursor_surface, wl_surface_destroy); D(wl->cursor_theme, wl_cursor_theme_destroy);
	D(wl->frac_scale, wp_fractional_scale_v1_destroy); D(wl->parent_vp, wp_viewport_destroy);
	D(wl->deco, zxdg_toplevel_decoration_v1_destroy); D(wl->toplevel, xdg_toplevel_destroy);
	D(wl->xdg_surface, xdg_surface_destroy); D(wl->surface, wl_surface_destroy);
	D(wl->keyboard, wl_keyboard_destroy); D(wl->pointer, wl_pointer_destroy); D(wl->seat, wl_seat_destroy);
	D(wl->frac_mgr, wp_fractional_scale_manager_v1_destroy); D(wl->viewporter, wp_viewporter_destroy);
	D(wl->deco_mgr, zxdg_decoration_manager_v1_destroy); D(wl->wm_base, xdg_wm_base_destroy);
	D(wl->shm, wl_shm_destroy); D(wl->subcomp, wl_subcompositor_destroy);
	D(wl->compositor, wl_compositor_destroy); D(wl->registry, wl_registry_destroy);
	D(wl->xkb_state, xkb_state_unref); D(wl->xkb_keymap, xkb_keymap_unref); D(wl->xkb_ctx, xkb_context_unref);
	D(wl->display, wl_display_disconnect);
	free(wl);
}

int  wl_get_fd(struct kimv_wl *wl)              { return wl_display_get_fd(wl->display); }
bool wl_is_configured(const struct kimv_wl *wl) { return wl->configured; }
bool wl_can_draw(const struct kimv_wl *wl) {
	return wl->configured && (!wl->frame_pending || wl->configure_pending) &&
	       (!wl->anim_slots[0].busy || !wl->anim_slots[1].busy) &&
	       (!wl->fb_slots[0].busy || !wl->fb_slots[1].busy);
}
bool wl_needs_flush(const struct kimv_wl *wl)   { return wl->need_flush; }
int  wl_phys_width(const struct kimv_wl *wl)    { return wl->phys_w; }
int  wl_phys_height(const struct kimv_wl *wl)   { return wl->phys_h; }
int  wl_scale_120(const struct kimv_wl *wl)     { return wl->scale_120; }
bool wl_is_fullscreen(const struct kimv_wl *wl) { return wl->fullscreen; }
void wl_set_title(struct kimv_wl *wl, const char *t) { if (wl && wl->toplevel && t) xdg_toplevel_set_title(wl->toplevel, t); }
void wl_set_fullscreen(struct kimv_wl *wl, bool fs) {
	if (wl && wl->toplevel) { if (fs) xdg_toplevel_set_fullscreen(wl->toplevel, NULL); else xdg_toplevel_unset_fullscreen(wl->toplevel); }
}

/* --- Zero-CPU Presentation --- */
static void frame_done(void *d, struct wl_callback *cb, uint32_t t) {
	(void)t; struct kimv_wl *wl = d;
	if (wl->frame_cb == cb) wl->frame_cb = NULL;
	wl_callback_destroy(cb); wl->frame_pending = false;
}
static const struct wl_callback_listener frame_l = { frame_done };

static void arm_frame(struct kimv_wl *wl, struct wl_surface *target) {
	D(wl->frame_cb, wl_callback_destroy);
	wl->frame_cb = wl_surface_frame(target);
	wl_callback_add_listener(wl->frame_cb, &frame_l, wl);
	wl->frame_pending = true;
}

static void set_opaque(struct kimv_wl *wl, struct wl_surface *sf, int w, int h) {
	if (w <= 0 || h <= 0) { wl_surface_set_opaque_region(sf, NULL); return; }
	struct wl_region *r = wl_compositor_create_region(wl->compositor);
	wl_region_add(r, 0, 0, w, h); wl_surface_set_opaque_region(sf, r); wl_region_destroy(r);
}

static void update_bar(struct kimv_wl *wl, struct bar_sub *b, bool vis, int y_log,
                       int pw, int ph, int lw, int lh, int fs, const char *txt, int cur,
                       uint32_t fg, uint8_t fga, uint32_t bg, uint8_t bga) {
	if (!b->surf) return;
	if (!vis || !txt || !txt[0] || pw <= 0 || ph <= 0 || lw <= 0 || lh <= 0) { bar_detach(b); return; }
	struct bar_key k; memset(&k, 0, sizeof(k));
	k.lw = lw; k.lh = lh; k.y = y_log; k.cursor = cur; k.fscale = fs;
	k.fg = fg; k.bg = bg; k.fga = fga; k.bga = bga;
	snprintf(k.text, sizeof(k.text), "%s", txt);
	if (b->attached && memcmp(&k, &b->key, sizeof(k)) == 0) return;

	struct shm_buf *s = shm_pick(wl, b->slots, pw, ph, WL_SHM_FORMAT_ARGB8888);
	if (!s) return;
	memset(s->pixels, 0, s->bytes);
	font_draw_bar(s->pixels, pw, ph, 0, fs, txt, cur, fg, fga, bg, bga);
	s->busy = true;
	wl_surface_attach(b->surf, s->buf, 0, 0);
	wp_viewport_set_destination(b->vp, lw, lh);
	wl_subsurface_set_position(b->sub, 0, y_log);
	wl_surface_damage_buffer(b->surf, 0, 0, pw, ph);
	wl_surface_commit(b->surf);
	b->attached = true; b->key = k;
}

static void attach_parent_buf(struct kimv_wl *wl, struct shm_buf *s) {
	wl_surface_attach(wl->surface, s->buf, 0, 0);
	if (wl->parent_vp) {
		wp_viewport_set_source(wl->parent_vp, wl_fixed_from_int(-1), wl_fixed_from_int(-1),
		                       wl_fixed_from_int(-1), wl_fixed_from_int(-1));
		wp_viewport_set_destination(wl->parent_vp, wl->logical_w, wl->logical_h);
	}
	wl_surface_damage_buffer(wl->surface, 0, 0, s->w, s->h);
	set_opaque(wl, wl->surface, wl->logical_w, wl->logical_h);
}

static bool present_fallback(struct kimv_wl *wl, const struct kimv_image *img, const struct kimv_view *view,
                             const struct kimv_overlay_style *ov, const char *ov_text,
                             bool cmd_active, const char *cmd_text, int cmd_cursor) {
	struct shm_buf *s = shm_pick(wl, wl->fb_slots, wl->phys_w, wl->phys_h, WL_SHM_FORMAT_XRGB8888);
	if (!s) return false;
	if (wl->img_attached && wl->img_surf) {
		wl_surface_attach(wl->img_surf, NULL, 0, 0); wl_surface_commit(wl->img_surf); wl->img_attached = false;
	}
	bar_detach(&wl->ov_bar); bar_detach(&wl->cmd_bar);
	render_frame(s->pixels, wl->phys_w, wl->phys_h, img, view, ov, ov_text, cmd_active, cmd_text, cmd_cursor);
	s->busy = wl->was_cpu_fallback = true; wl->configure_pending = false;
	attach_parent_buf(wl, s);
	arm_frame(wl, wl->surface);
	wl_surface_commit(wl->surface);
	return true;
}

static struct wl_buffer *bind_img(struct kimv_wl *wl, const struct kimv_image *img, struct wl_buffer **old_b) {
	*old_b = NULL;
	uint32_t fmt = img->fmt == KIMV_PIX_ARGB32 ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888;
	if (img->shm_fd >= 0 && img->pixels_bytes > 0 && img->pixels_bytes <= (size_t)INT32_MAX) {
		shm_release_pair(wl->anim_slots);
		struct wl_shm_pool *pool = wl_shm_create_pool(wl->shm, img->shm_fd, (int32_t)img->pixels_bytes);
		if (!pool) return NULL;
		struct wl_buffer *nb = wl_shm_pool_create_buffer(pool, 0, img->w, img->h, img->w * 4, fmt);
		wl_shm_pool_destroy(pool);
		if (!nb) return NULL;
		*old_b = wl->img_buf; wl->img_buf = nb; return nb;
	}
	*old_b = wl->img_buf; wl->img_buf = NULL;
	struct shm_buf *s = shm_pick(wl, wl->anim_slots, img->w, img->h, fmt);
	if (!s) return NULL;
	wl->anim_cur = (s == &wl->anim_slots[1]) ? 1 : 0;
	memcpy(s->pixels, img->pixels, (size_t)img->w * (size_t)img->h * 4u);
	s->busy = true;
	return s->buf;
}

static inline wl_fixed_t clamp_fx(double v, wl_fixed_t lo, wl_fixed_t hi) {
	wl_fixed_t f = wl_fixed_from_double(v);
	return f < lo ? lo : (f > hi ? hi : f);
}

bool wl_present(struct kimv_wl *wl, const struct kimv_image *img, const struct kimv_view *view,
                const struct kimv_overlay_style *ov, const char *ov_text,
                bool cmd_active, const char *cmd_text, int cmd_cursor) {
	if (!wl || !wl->configured || !view || wl->logical_w <= 0 || wl->logical_h <= 0) return false;
	struct kimv_viewport vp = view_calc_viewport(view, img, wl->logical_w, wl->logical_h, wl->scale_120);
	if (!wl->subcomp || !wl->viewporter || vp.needs_cpu)
		return present_fallback(wl, img, view, ov, ov_text, cmd_active, cmd_text, cmd_cursor);

	if (wl->was_cpu_fallback) shm_release_pair(wl->fb_slots);
	bool bg_chg = wl->was_cpu_fallback || wl->last_bg_lw != wl->logical_w || wl->last_bg_lh != wl->logical_h;
	struct shm_buf *bg_s = NULL;
	if (!view->bg_checks) {
		if (wl->checks_buf.buf) { if (wl->checks_buf.busy) wl->checks_buf.destroy_on_release = true; else shm_destroy(&wl->checks_buf); }
		if (!wl->bg_is_1x1 || wl->last_bg_rgb != view->bg_rgb || bg_chg) {
			if (!shm_ensure(wl, &wl->bg1x1, 1, 1, WL_SHM_FORMAT_XRGB8888)) return false;
			wl->bg1x1.pixels[0] = 0xFF000000u | (view->bg_rgb & 0xFFFFFFu);
			wl->bg_is_1x1 = true; wl->last_bg_rgb = view->bg_rgb; bg_s = &wl->bg1x1;
		}
	} else if (wl->bg_is_1x1 || bg_chg || !wl->checks_buf.buf) {
		if (!shm_ensure(wl, &wl->checks_buf, wl->logical_w, wl->logical_h, WL_SHM_FORMAT_XRGB8888)) return false;
		for (int y = 0; y < wl->logical_h; y++) {
			uint32_t *r = wl->checks_buf.pixels + (size_t)y * (size_t)wl->logical_w;
			for (int x = 0; x < wl->logical_w; x++) r[x] = (((x >> 4) ^ (y >> 4)) & 1) ? 0xFFC0C0C0u : 0xFF808080u;
		}
		wl->bg_is_1x1 = false; bg_s = &wl->checks_buf;
	}
	if (bg_s) {
		attach_parent_buf(wl, bg_s);
		wl->last_bg_lw = wl->logical_w; wl->last_bg_lh = wl->logical_h;
	}
	wl->was_cpu_fallback = wl->configure_pending = false;

	int fs = (ov && ov->font_scale > 0) ? (ov->font_scale > 16 ? 16 : ov->font_scale) : 1;
	int bph = KIMV_FONT_H * fs + 8 * fs;
	int blh = (bph * 120 + wl->scale_120 / 2) / (wl->scale_120 > 0 ? wl->scale_120 : 120);
	blh = blh < 1 ? 1 : (blh > wl->logical_h ? wl->logical_h : blh);
	int ovy = (ov && ov->position_bottom) ? (wl->logical_h - blh - (cmd_active ? blh : 0)) : 0;
	update_bar(wl, &wl->ov_bar, ov && ov->visible && ov_text && ov_text[0], ovy < 0 ? 0 : ovy,
	           wl->phys_w, bph, wl->logical_w, blh, fs, ov_text, -1,
	           ov ? ov->text_rgb : 0xFFFFFFu, ov ? ov->text_alpha : 0xFF, ov ? ov->bg_rgb : 0, ov ? ov->bg_alpha : 0xC3);
	update_bar(wl, &wl->cmd_bar, cmd_active && cmd_text, wl->logical_h - blh,
	           wl->phys_w, bph, wl->logical_w, blh, fs, cmd_text, cmd_cursor, 0xFFFFFFu, 0xFF, 0, 0xE0);

	struct wl_buffer *old_b = NULL;
	if (!vp.visible || !img) {
		if (wl->img_attached) { wl_surface_attach(wl->img_surf, NULL, 0, 0); wl_surface_commit(wl->img_surf); wl->img_attached = false; }
		if (!img) { D(wl->img_buf, wl_buffer_destroy); wl->img_buf = NULL; shm_release_pair(wl->anim_slots); wl->bound_img_gen = 0; }
		arm_frame(wl, wl->surface);
		wl_surface_commit(wl->surface);
		return true;
	}
	if (img->gen != wl->bound_img_gen) {
		struct wl_buffer *nb = bind_img(wl, img, &old_b);
		if (!nb) return false;
		wl->bound_img_gen = img->gen; wl->img_attached = true;
		wl_surface_attach(wl->img_surf, nb, 0, 0);
		wl_surface_damage_buffer(wl->img_surf, 0, 0, img->w, img->h);
	} else if (!wl->img_attached) {
		struct wl_buffer *ab = wl->img_buf ? wl->img_buf : wl->anim_slots[wl->anim_cur].buf;
		if (!ab) return false;
		wl->img_attached = true;
		wl_surface_attach(wl->img_surf, ab, 0, 0);
	}

	wl_fixed_t mx = wl_fixed_from_int((vp.wl_transform & 1) ? img->h : img->w);
	wl_fixed_t my = wl_fixed_from_int((vp.wl_transform & 1) ? img->w : img->h);
	wl_fixed_t fx0 = clamp_fx(vp.src_x, 0, mx - 1), fy0 = clamp_fx(vp.src_y, 0, my - 1);
	wl_fixed_t fx1 = clamp_fx(vp.src_x + vp.src_w, fx0 + 1, mx), fy1 = clamp_fx(vp.src_y + vp.src_h, fy0 + 1, my);
	wl_surface_set_buffer_transform(wl->img_surf, vp.wl_transform);
	wp_viewport_set_source(wl->img_vp, fx0, fy0, fx1 - fx0, fy1 - fy0);
	wp_viewport_set_destination(wl->img_vp, vp.dst_w, vp.dst_h);
	wl_subsurface_set_position(wl->img_sub, vp.dst_x, vp.dst_y);
	set_opaque(wl, wl->img_surf, img->fmt == KIMV_PIX_XRGB32 ? vp.dst_w : 0, img->fmt == KIMV_PIX_XRGB32 ? vp.dst_h : 0);
	wl_surface_damage(wl->img_surf, 0, 0, vp.dst_w, vp.dst_h);
	/* Occlusion-safe frame callback: always attach to visible img_surf on Umbriel/Wayland. */
	arm_frame(wl, wl->img_surf);
	wl_surface_commit(wl->img_surf);
	wl_surface_commit(wl->surface);
	D(old_b, wl_buffer_destroy);
	return true;
}

bool wl_prepare_read(struct kimv_wl *wl) {
	while (wl_display_prepare_read(wl->display) != 0)
		if (wl_display_dispatch_pending(wl->display) < 0) return false;
	wl->need_flush = false;
	while (wl_display_flush(wl->display) < 0) {
		if (errno == EAGAIN) { wl->need_flush = true; break; }
		wl_display_cancel_read(wl->display); return false;
	}
	return true;
}
bool wl_finish_read(struct kimv_wl *wl, bool readable, bool writable) {
	if (readable) {
		if (wl_display_read_events(wl->display) < 0 || wl_display_dispatch_pending(wl->display) < 0) return false;
	} else {
		wl_display_cancel_read(wl->display);
	}
	if (writable && wl->need_flush) {
		if (wl_display_flush(wl->display) >= 0) wl->need_flush = false;
		else if (errno != EAGAIN) return false;
	}
	return true;
}
int wl_next_repeat_ms(struct kimv_wl *wl) {
	if (!wl->repeating || wl->repeat_rate <= 0) return -1;
	int64_t diff = wl->next_repeat_ns - now_ns();
	if (diff <= 0) return 0;
	int64_t ms = (diff + 999999LL) / 1000000LL;
	return ms > INT_MAX ? INT_MAX : (int)ms;
}
void wl_process_repeat(struct kimv_wl *wl) {
	if (!wl->repeating || wl->repeat_rate <= 0) return;
	int64_t now = now_ns();
	if (now >= wl->next_repeat_ns) { dispatch_kc(wl, wl->repeat_keycode); wl->next_repeat_ns = now + 1000000000LL / wl->repeat_rate; }
}
