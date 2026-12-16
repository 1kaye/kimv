#include "wl.h"
#include "font.h"
#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-foreign-unstable-v2-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stddef.h>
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
struct shm_buf { struct wl_buffer *buf; uint32_t *pixels; size_t bytes; int w, h; uint32_t fmt; bool busy, destroy_on_release; };
struct bar_key { int lw, lh, pw, ph, y, cur, fs; uint32_t fg, bg; uint8_t fga, bga; char text[528]; };
struct sub_layer { struct wl_surface *surf; struct wl_subsurface *sub; struct wp_viewport *vp; struct shm_buf slots[2]; bool attached; };

struct kimv_wl {
	struct wl_display *display; struct wl_registry *registry;
	struct wl_compositor *compositor; struct wl_subcompositor *subcomp; struct wl_shm *shm;
	struct wl_seat *seat; struct wl_keyboard *keyboard; struct wl_pointer *pointer;
	struct xdg_wm_base *wm_base; struct zxdg_decoration_manager_v1 *deco_mgr;
	struct zxdg_exporter_v2 *exporter; struct zxdg_exported_v2 *exported; char export_handle[128];
	struct wp_viewporter *viewporter; struct wp_fractional_scale_manager_v1 *frac_mgr;
	struct wp_cursor_shape_manager_v1 *cursor_shape_mgr; struct wp_cursor_shape_device_v1 *cursor_shape_dev;
	struct wl_cursor_theme *cursor_theme; struct wl_surface *cursor_surface, *surface;
	struct wl_data_device_manager *data_dev_mgr; struct wl_data_device *data_device;
	struct dnd_offer *offers, *dnd_active;
	struct xdg_surface *xdg_surface; struct xdg_toplevel *toplevel;
	struct zxdg_toplevel_decoration_v1 *deco; struct wp_fractional_scale_v1 *frac_scale;
	struct wp_viewport *parent_vp; struct wl_region *empty_reg; struct wl_buffer *img_buf;
	struct shm_buf parent_slots[2]; /* shared by bg 1x1, checks, and lazy CPU fallback */
	struct sub_layer layers[3];     /* 0 = image (+anim slots), 1 = overlay, 2 = cmd */
	struct bar_key bar_keys[2];
	struct xkb_context *xkb_ctx; struct xkb_keymap *xkb_keymap; struct xkb_state *xkb_state;
	struct wl_callback *frame_cb;
	uint64_t bound_img_gen; int64_t next_repeat_ns;
	uint32_t data_dev_mgr_ver, dnd_serial, last_bg_rgb, ptr_enter_serial, repeat_keycode;
	int init_w, init_h, logical_w, logical_h, phys_w, phys_h, pending_w, pending_h, scale_120;
	int last_bg_lw, last_bg_lh, anim_cur, repeat_rate, repeat_delay;
	double ptr_x, ptr_y;
	bool enable_dnd, last_bg_checks, bg_valid, frame_pending, configure_pending, need_flush;
	bool configured, fullscreen, pending_fs, dragging, repeating;
	struct kimv_wl_callbacks cbs; void *ud;
};

static int64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec; }
static inline int clamp_dim(int d, int fb) { d = d <= 0 ? fb : d; return d < 1 ? 1 : (d > MAX_WIN_DIM ? MAX_WIN_DIM : d); }

static void shm_destroy(struct shm_buf *s) {
	D(s->buf, wl_buffer_destroy); s->buf = NULL;
	if (s->pixels && s->bytes > 0) { munmap(s->pixels, s->bytes); s->pixels = NULL; }
	s->bytes = 0; s->w = s->h = 0; s->busy = s->destroy_on_release = false;
}
static void shm_free_pair(struct shm_buf sl[2], bool force) {
	for (int i = 0; i < 2; i++) if (sl[i].buf) { if (!force && sl[i].busy) sl[i].destroy_on_release = true; else shm_destroy(&sl[i]); }
}
static void buf_release(void *d, struct wl_buffer *b) { (void)b; struct shm_buf *s = d; s->busy = false; if (s->destroy_on_release) shm_destroy(s); }
static const struct wl_buffer_listener buf_l = { .release = buf_release };

static struct wl_buffer *shm_wrap_fd(struct kimv_wl *wl, int fd, size_t bytes, int w, int h, uint32_t fmt) {
	if (!wl->shm || fd < 0 || bytes == 0 || bytes > (size_t)INT32_MAX) return NULL;
	struct wl_shm_pool *pool = wl_shm_create_pool(wl->shm, fd, (int32_t)bytes);
	if (!pool) return NULL;
	struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, fmt);
	wl_shm_pool_destroy(pool); return buf;
}

static struct shm_buf *shm_pick(struct kimv_wl *wl, struct shm_buf sl[2], int w, int h, uint32_t fmt) {
	int idx = !sl[0].busy ? 0 : (!sl[1].busy ? 1 : -1);
	if (idx < 0 || w <= 0 || h <= 0 || w > 65535 || h > 65535) return NULL;
	struct shm_buf *s = &sl[idx];
	if (s->buf && s->w == w && s->h == h && s->fmt == fmt) return s;
	shm_destroy(s);
	uint64_t bytes = (uint64_t)w * (uint64_t)h * 4ULL;
	if (bytes == 0 || bytes > (uint64_t)INT32_MAX) return NULL;
	int fd = memfd_create("kimv-shm", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) { if (fd >= 0) close(fd); return NULL; }
	void *mem = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) { close(fd); return NULL; }
	struct wl_buffer *buf = shm_wrap_fd(wl, fd, (size_t)bytes, w, h, fmt); close(fd);
	if (!buf) { munmap(mem, (size_t)bytes); return NULL; }
	wl_buffer_add_listener(buf, &buf_l, s);
	s->buf = buf; s->pixels = mem; s->bytes = (size_t)bytes;
	s->w = w; s->h = h; s->fmt = fmt; s->busy = s->destroy_on_release = false;
	return s;
}

static bool update_phys_size(struct kimv_wl *wl, bool notify) {
	int lw = clamp_dim(wl->logical_w, wl->init_w), lh = clamp_dim(wl->logical_h, wl->init_h);
	int pw = clamp_dim((int)(((int64_t)lw * wl->scale_120 + 60) / 120), 1);
	int ph = clamp_dim((int)(((int64_t)lh * wl->scale_120 + 60) / 120), 1);
	bool chg = (pw != wl->phys_w || ph != wl->phys_h);
	wl->phys_w = pw; wl->phys_h = ph;
	if (chg && notify && wl->configured && wl->cbs.on_resize) wl->cbs.on_resize(wl->ud, pw, ph, wl->scale_120);
	return chg;
}

/* --- Fractional scale & xdg-shell --- */
static void frac_cb(void *d, struct wp_fractional_scale_v1 *f, uint32_t s) { (void)f; struct kimv_wl *wl = d; if (s >= 60 && s <= 1200) { wl->scale_120 = (int)s; update_phys_size(wl, true); } }
static const struct wp_fractional_scale_v1_listener frac_l = { frac_cb };
static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_l = { wm_ping };
static void xdg_cfg(void *d, struct xdg_surface *sf, uint32_t s) {
	struct kimv_wl *wl = d; xdg_surface_ack_configure(sf, s);
	int nw = clamp_dim(wl->pending_w > 0 ? wl->pending_w : wl->logical_w, wl->init_w);
	int nh = clamp_dim(wl->pending_h > 0 ? wl->pending_h : wl->logical_h, wl->init_h);
	bool chg = (nw != wl->logical_w || nh != wl->logical_h) || !wl->configured;
	wl->logical_w = nw; wl->logical_h = nh; wl->fullscreen = wl->pending_fs;
	wl->configured = wl->configure_pending = true;
	if ((update_phys_size(wl, false) || chg) && wl->cbs.on_resize) wl->cbs.on_resize(wl->ud, wl->phys_w, wl->phys_h, wl->scale_120);
}
static const struct xdg_surface_listener xdg_surf_l = { xdg_cfg };
static void tl_cfg(void *d, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *st) {
	(void)tl; struct kimv_wl *wl = d; wl->pending_w = w; wl->pending_h = h; wl->pending_fs = false;
	uint32_t *s; wl_array_for_each(s, st) if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN) wl->pending_fs = true;
}
static void tl_close(void *d, struct xdg_toplevel *tl) { (void)tl; struct kimv_wl *wl = d; if (wl->cbs.on_close) wl->cbs.on_close(wl->ud); }
static const struct xdg_toplevel_listener tl_l = { .configure = tl_cfg, .close = tl_close };

/* --- Keyboard, Cursor, Pointer, Seat --- */
static void dispatch_kc(struct kimv_wl *wl, uint32_t kc) {
	if (!wl->xkb_state || !wl->cbs.on_key) return;
	wl->cbs.on_key(wl->ud, xkb_state_key_get_one_sym(wl->xkb_state, kc), xkb_state_key_get_utf32(wl->xkb_state, kc),
		xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0,
		xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0,
		xkb_state_mod_name_is_active(wl->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0);
}
static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t sz) {
	(void)k; struct kimv_wl *wl = d;
	char *m = fmt == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 ? mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	close(fd);
	if (m == MAP_FAILED) return;
	D(wl->xkb_state, xkb_state_unref); D(wl->xkb_keymap, xkb_keymap_unref);
	wl->xkb_keymap = xkb_keymap_new_from_string(wl->xkb_ctx, m, XKB_KEYMAP_FORMAT_TEXT_V1, 0); munmap(m, sz);
	wl->xkb_state = wl->xkb_keymap ? xkb_state_new(wl->xkb_keymap) : NULL;
}
static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *a) { (void)d; (void)k; (void)s; (void)sf; (void)a; }
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) { (void)k; (void)s; (void)sf; ((struct kimv_wl *)d)->repeating = false; }
static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t st) {
	(void)k; (void)s; (void)t; struct kimv_wl *wl = d; uint32_t kc = key + 8;
	if (st == WL_KEYBOARD_KEY_STATE_PRESSED) {
		dispatch_kc(wl, kc);
		wl->repeating = wl->xkb_keymap && xkb_keymap_key_repeats(wl->xkb_keymap, kc) && wl->repeat_rate > 0;
		if (wl->repeating) { wl->repeat_keycode = kc; wl->next_repeat_ns = now_ns() + (int64_t)wl->repeat_delay * 1000000LL; }
	} else if (st == WL_KEYBOARD_KEY_STATE_RELEASED && wl->repeating && wl->repeat_keycode == kc) wl->repeating = false;
}
static void kb_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dp, uint32_t lt, uint32_t lk, uint32_t g) { (void)k; (void)s; struct kimv_wl *wl = d; if (wl->xkb_state) xkb_state_update_mask(wl->xkb_state, dp, lt, lk, 0, 0, g); }
static void kb_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) { (void)k; struct kimv_wl *wl = d; wl->repeat_rate = r; wl->repeat_delay = dl > 0 ? dl : 300; }
static const struct wl_keyboard_listener kb_l = { kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_rep };

static void set_cursor(struct kimv_wl *wl, bool grab) {
	if (!wl->pointer || !wl->ptr_enter_serial) return;
	if (wl->cursor_shape_mgr) {
		if (!wl->cursor_shape_dev) wl->cursor_shape_dev = wp_cursor_shape_manager_v1_get_pointer(wl->cursor_shape_mgr, wl->pointer);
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
	struct wl_buffer *b = (c && c->image_count) ? wl_cursor_image_get_buffer(c->images[0]) : NULL;
	if (!b) return;
	struct wl_cursor_image *ci = c->images[0];
	wl_pointer_set_cursor(wl->pointer, wl->ptr_enter_serial, wl->cursor_surface, (int32_t)ci->hotspot_x, (int32_t)ci->hotspot_y);
	wl_surface_attach(wl->cursor_surface, b, 0, 0);
	wl_surface_damage_buffer(wl->cursor_surface, 0, 0, (int32_t)ci->width, (int32_t)ci->height);
	wl_surface_commit(wl->cursor_surface);
}
static void ptr_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y) {
	(void)p; (void)sf; struct kimv_wl *wl = d;
	wl->ptr_enter_serial = s; wl->ptr_x = wl_fixed_to_double(x); wl->ptr_y = wl_fixed_to_double(y); set_cursor(wl, wl->dragging);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *sf) { (void)p; (void)s; (void)sf; struct kimv_wl *wl = d; wl->dragging = false; wl->ptr_enter_serial = 0; }
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
	(void)p; (void)t; struct kimv_wl *wl = d; double nx = wl_fixed_to_double(x), ny = wl_fixed_to_double(y);
	if (wl->dragging && wl->cbs.on_pointer_drag) wl->cbs.on_pointer_drag(wl->ud, (nx - wl->ptr_x) * wl->scale_120 / 120.0, (ny - wl->ptr_y) * wl->scale_120 / 120.0);
	wl->ptr_x = nx; wl->ptr_y = ny;
}
static void ptr_btn(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st) { (void)p; (void)s; (void)t; struct kimv_wl *wl = d; if (b == BTN_LEFT) { wl->dragging = (st == WL_POINTER_BUTTON_STATE_PRESSED); set_cursor(wl, wl->dragging); } }
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t ax, wl_fixed_t val) {
	(void)p; (void)t; struct kimv_wl *wl = d;
	if (ax != WL_POINTER_AXIS_VERTICAL_SCROLL || !wl->cbs.on_pointer_scroll) return;
	double st = -wl_fixed_to_double(val) / 15.0; st = st > 1.5 ? 1.5 : (st < -1.5 ? -1.5 : st);
	if (st != 0.0) wl->cbs.on_pointer_scroll(wl->ud, st, wl->ptr_x * wl->scale_120 / 120.0, wl->ptr_y * wl->scale_120 / 120.0);
}
static const struct wl_pointer_listener ptr_l = { .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_btn, .axis = ptr_axis };

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
	struct kimv_wl *wl = d;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !wl->keyboard) { wl->keyboard = wl_seat_get_keyboard(seat); wl_keyboard_add_listener(wl->keyboard, &kb_l, wl); }
	else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && wl->keyboard) { wl_keyboard_destroy(wl->keyboard); wl->keyboard = NULL; wl->repeating = false; }
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !wl->pointer) { wl->pointer = wl_seat_get_pointer(seat); wl_pointer_add_listener(wl->pointer, &ptr_l, wl); }
	else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && wl->pointer) {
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
	static const char *const ms[3] = { "text/plain", "text/plain;charset=utf-8", "text/uri-list" };
	for (int i = 0; o && m && i < 3; i++) if (!strcmp(m, ms[i]) && i + 1 > o->prio) { o->prio = i + 1; o->mime = ms[i]; }
}
static void onop(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_l = { offer_mime, onop, onop };
static void dd_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *off) {
	(void)dev; struct kimv_wl *wl = d; struct dnd_offer *o = calloc(1, sizeof(*o));
	if (!o) { wl_data_offer_destroy(off); return; }
	o->offer = off; o->next = wl->offers; wl->offers = o; wl_data_offer_add_listener(off, &offer_l, o);
}
static void dd_enter(void *d, struct wl_data_device *dev, uint32_t ser, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *off) {
	(void)dev; (void)sf; (void)x; (void)y; struct kimv_wl *wl = d; offer_destroy(wl, wl->dnd_active);
	if (!off) return;
	struct dnd_offer *o = wl_data_offer_get_user_data(off); wl->dnd_active = o; wl->dnd_serial = ser;
	wl_data_offer_accept(off, ser, o->mime);
	if (wl->data_dev_mgr_ver >= 3) { uint32_t a = o->mime ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : 0; wl_data_offer_set_actions(off, a, a); }
}
static void dd_leave(void *d, struct wl_data_device *dev) { (void)dev; offer_destroy(d, ((struct kimv_wl *)d)->dnd_active); }
static void dd_motion(void *d, struct wl_data_device *dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)dev; (void)t; (void)x; (void)y; struct kimv_wl *wl = d; if (wl->dnd_active) wl_data_offer_accept(wl->dnd_active->offer, wl->dnd_serial, wl->dnd_active->mime); }
static void dd_drop(void *d, struct wl_data_device *dev) {
	(void)dev; struct kimv_wl *wl = d; struct dnd_offer *o = wl->dnd_active; int fds[2];
	if (!o || !o->mime || pipe2(fds, O_CLOEXEC) != 0) { offer_destroy(wl, o); return; }
	wl_data_offer_receive(o->offer, o->mime, fds[1]); close(fds[1]); wl_display_flush(wl->display);
	size_t cap = 4096, len = 0; char *buf = malloc(cap); int64_t end = now_ns() + 500000000LL;
	while (buf && len < 262144) {
		int rem = (int)((end - now_ns()) / 1000000LL); struct pollfd pfd = { .fd = fds[0], .events = POLLIN };
		int pr = rem > 0 ? poll(&pfd, 1, rem) : 0;
		if (pr < 0 && errno == EINTR) continue;
		if (pr <= 0 || !(pfd.revents & POLLIN)) break;
		if (len + 4096 > cap) { char *nb = realloc(buf, cap * 2); if (!nb) break; buf = nb; cap *= 2; }
		ssize_t n = read(fds[0], buf + len, cap - len);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;
		len += (size_t)n;
	}
	close(fds[0]); if (wl->data_dev_mgr_ver >= 3) wl_data_offer_finish(o->offer);
	offer_destroy(wl, o); if (buf && len > 0 && wl->cbs.on_drop) wl->cbs.on_drop(wl->ud, buf, len);
	free(buf);
}
static void dd_sel(void *d, struct wl_data_device *dev, struct wl_data_offer *off) { (void)dev; if (off) offer_destroy(d, wl_data_offer_get_user_data(off)); }
static const struct wl_data_device_listener dd_l = { dd_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_sel };
static void ensure_dnd(struct kimv_wl *wl) {
	if (!wl->enable_dnd || wl->data_device || !wl->data_dev_mgr || !wl->seat) return;
	if ((wl->data_device = wl_data_device_manager_get_data_device(wl->data_dev_mgr, wl->seat))) wl_data_device_add_listener(wl->data_device, &dd_l, wl);
}

/* --- Registry & Lifecycle --- */
static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
	struct kimv_wl *wl = d;
	static const struct { size_t off; const struct wl_interface *itf; uint32_t mv; } tbl[] = {
		{ offsetof(struct kimv_wl, compositor), &wl_compositor_interface, 4 },
		{ offsetof(struct kimv_wl, subcomp), &wl_subcompositor_interface, 1 },
		{ offsetof(struct kimv_wl, shm), &wl_shm_interface, 1 },
		{ offsetof(struct kimv_wl, cursor_shape_mgr), &wp_cursor_shape_manager_v1_interface, 1 },
		{ offsetof(struct kimv_wl, deco_mgr), &zxdg_decoration_manager_v1_interface, 1 },
		{ offsetof(struct kimv_wl, viewporter), &wp_viewporter_interface, 1 },
		{ offsetof(struct kimv_wl, frac_mgr), &wp_fractional_scale_manager_v1_interface, 1 },
		{ offsetof(struct kimv_wl, exporter), &zxdg_exporter_v2_interface, 1 },
	};
	for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++)
		if (!strcmp(iface, tbl[i].itf->name)) { *(void **)((char *)wl + tbl[i].off) = wl_registry_bind(reg, name, tbl[i].itf, ver < tbl[i].mv ? ver : tbl[i].mv); return; }
	if (!strcmp(iface, xdg_wm_base_interface.name)) { wl->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, ver < 2 ? ver : 2); xdg_wm_base_add_listener(wl->wm_base, &wm_l, wl); }
	else if (!strcmp(iface, wl_seat_interface.name)) { wl->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 4 ? ver : 4); wl_seat_add_listener(wl->seat, &seat_l, wl); ensure_dnd(wl); }
	else if (!strcmp(iface, wl_data_device_manager_interface.name) && wl->enable_dnd) {
		wl->data_dev_mgr_ver = ver < 3 ? ver : 3;
		wl->data_dev_mgr = wl_registry_bind(reg, name, &wl_data_device_manager_interface, wl->data_dev_mgr_ver); ensure_dnd(wl);
	}
}
static void reg_rem(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_l = { reg_global, reg_rem };

static void sub_detach(struct sub_layer *l, struct bar_key *k, bool free_slots) {
	if (!l->surf) return;
	if (l->attached) { wl_surface_attach(l->surf, NULL, 0, 0); wl_surface_commit(l->surf); l->attached = false; }
	if (free_slots) shm_free_pair(l->slots, false);
	if (k) memset(k, 0, sizeof(*k));
}

struct kimv_wl *wl_create(const char *app_id, const char *title, int init_w, int init_h,
                          bool fullscreen, bool enable_dnd, const struct kimv_wl_callbacks *cbs, void *ud) {
	struct kimv_wl *wl = calloc(1, sizeof(*wl));
	if (!wl) return NULL;
	wl->init_w = clamp_dim(init_w, 1280); wl->init_h = clamp_dim(init_h, 720);
	wl->scale_120 = 120; wl->repeat_rate = 25; wl->repeat_delay = 300;
	wl->enable_dnd = enable_dnd; if (cbs) wl->cbs = *cbs; wl->ud = ud;

	if (!(wl->display = wl_display_connect(NULL))) { fprintf(stderr, "kimv: failed to connect to Wayland display\n"); free(wl); return NULL; }
	wl->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	wl->registry = wl_display_get_registry(wl->display);
	wl_registry_add_listener(wl->registry, &reg_l, wl); wl_display_roundtrip(wl->display);
	if (!wl->compositor || !wl->shm || !wl->wm_base) { fprintf(stderr, "kimv: missing required Wayland globals\n"); wl_destroy(wl); return NULL; }

	wl->surface = wl_compositor_create_surface(wl->compositor);
	wl->xdg_surface = xdg_wm_base_get_xdg_surface(wl->wm_base, wl->surface);
	xdg_surface_add_listener(wl->xdg_surface, &xdg_surf_l, wl);
	wl->toplevel = xdg_surface_get_toplevel(wl->xdg_surface);
	xdg_toplevel_add_listener(wl->toplevel, &tl_l, wl);
	xdg_toplevel_set_app_id(wl->toplevel, app_id && app_id[0] ? app_id : "kimv");
	xdg_toplevel_set_title(wl->toplevel, title && title[0] ? title : "kimv");
	if (wl->deco_mgr) { wl->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(wl->deco_mgr, wl->toplevel); zxdg_toplevel_decoration_v1_set_mode(wl->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE); }
	if (wl->viewporter) wl->parent_vp = wp_viewporter_get_viewport(wl->viewporter, wl->surface);
	if (wl->viewporter && wl->frac_mgr) { wl->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(wl->frac_mgr, wl->surface); wp_fractional_scale_v1_add_listener(wl->frac_scale, &frac_l, wl); }
	if (wl->subcomp && wl->viewporter) {
		wl->empty_reg = wl_compositor_create_region(wl->compositor);
		for (int i = 0; i < 3; i++) {
			struct sub_layer *l = &wl->layers[i];
			l->surf = wl_compositor_create_surface(wl->compositor); wl_surface_set_input_region(l->surf, wl->empty_reg);
			l->sub = wl_subcompositor_get_subsurface(wl->subcomp, l->surf, wl->surface); wl_subsurface_set_sync(l->sub);
			if (i > 0) wl_subsurface_place_above(l->sub, wl->layers[i - 1].surf);
			l->vp = wp_viewporter_get_viewport(wl->viewporter, l->surf);
		}
	}
	if (fullscreen) xdg_toplevel_set_fullscreen(wl->toplevel, NULL);
	wl_surface_commit(wl->surface); wl_display_roundtrip(wl->display);
	return wl;
}

void wl_destroy(struct kimv_wl *wl) {
	if (!wl) return;
	D(wl->img_buf, wl_buffer_destroy); shm_free_pair(wl->parent_slots, true);
	for (int i = 2; i >= 0; i--) {
		shm_free_pair(wl->layers[i].slots, true);
		D(wl->layers[i].vp, wp_viewport_destroy); D(wl->layers[i].sub, wl_subsurface_destroy); D(wl->layers[i].surf, wl_surface_destroy);
	}
	while (wl->offers) offer_destroy(wl, wl->offers);
	D(wl->empty_reg, wl_region_destroy); D(wl->frame_cb, wl_callback_destroy);
	D(wl->data_device, wl_data_device_destroy); D(wl->data_dev_mgr, wl_data_device_manager_destroy);
	D(wl->cursor_shape_dev, wp_cursor_shape_device_v1_destroy); D(wl->cursor_shape_mgr, wp_cursor_shape_manager_v1_destroy);
	D(wl->cursor_surface, wl_surface_destroy); D(wl->cursor_theme, wl_cursor_theme_destroy);
	D(wl->frac_scale, wp_fractional_scale_v1_destroy); D(wl->parent_vp, wp_viewport_destroy);
	D(wl->exported, zxdg_exported_v2_destroy); D(wl->exporter, zxdg_exporter_v2_destroy);
	D(wl->deco, zxdg_toplevel_decoration_v1_destroy); D(wl->toplevel, xdg_toplevel_destroy);
	D(wl->xdg_surface, xdg_surface_destroy); D(wl->surface, wl_surface_destroy);
	D(wl->keyboard, wl_keyboard_destroy); D(wl->pointer, wl_pointer_destroy); D(wl->seat, wl_seat_destroy);
	D(wl->frac_mgr, wp_fractional_scale_manager_v1_destroy); D(wl->viewporter, wp_viewporter_destroy);
	D(wl->deco_mgr, zxdg_decoration_manager_v1_destroy); D(wl->wm_base, xdg_wm_base_destroy);
	D(wl->shm, wl_shm_destroy); D(wl->subcomp, wl_subcompositor_destroy);
	D(wl->compositor, wl_compositor_destroy); D(wl->registry, wl_registry_destroy);
	D(wl->xkb_state, xkb_state_unref); D(wl->xkb_keymap, xkb_keymap_unref); D(wl->xkb_ctx, xkb_context_unref);
	D(wl->display, wl_display_disconnect); free(wl);
}

int  wl_get_fd(struct kimv_wl *wl)              { return wl_display_get_fd(wl->display); }
bool wl_is_configured(const struct kimv_wl *wl) { return wl->configured; }
bool wl_needs_flush(const struct kimv_wl *wl)   { return wl->need_flush; }
int  wl_phys_width(const struct kimv_wl *wl)    { return wl->phys_w; }
int  wl_phys_height(const struct kimv_wl *wl)   { return wl->phys_h; }
int  wl_scale_120(const struct kimv_wl *wl)     { return wl->scale_120; }
bool wl_is_fullscreen(const struct kimv_wl *wl) { return wl->fullscreen; }
bool wl_can_draw(const struct kimv_wl *wl) {
	return wl->configured && (!wl->frame_pending || wl->configure_pending) &&
	       (!wl->layers[0].slots[0].busy || !wl->layers[0].slots[1].busy) && (!wl->parent_slots[0].busy || !wl->parent_slots[1].busy);
}
void wl_set_title(struct kimv_wl *wl, const char *t) { if (wl && wl->toplevel && t) xdg_toplevel_set_title(wl->toplevel, t); }
void wl_set_fullscreen(struct kimv_wl *wl, bool fs) { if (wl && wl->toplevel) { if (fs) xdg_toplevel_set_fullscreen(wl->toplevel, NULL); else xdg_toplevel_unset_fullscreen(wl->toplevel); } }

static void exp_handle(void *d, struct zxdg_exported_v2 *e, const char *h) {
	(void)e; struct kimv_wl *wl = d;
	if (h && *h) snprintf(wl->export_handle, sizeof(wl->export_handle), "%s", h);
}
static const struct zxdg_exported_v2_listener exp_l = { exp_handle };

void wl_unexport_toplevel(struct kimv_wl *wl) {
	if (!wl || !wl->exported) return;
	zxdg_exported_v2_destroy(wl->exported); wl->exported = NULL;
	wl->export_handle[0] = '\0'; wl->need_flush = true;
}

bool wl_export_toplevel(struct kimv_wl *wl, char *out, size_t out_sz) {
	if (!wl || !wl->exporter || !wl->surface || !out || out_sz < 16) return false;
	wl_unexport_toplevel(wl);
	struct wl_event_queue *q = wl_display_create_queue(wl->display);
	if (!q) return false;
	struct zxdg_exporter_v2 *wrap = wl_proxy_create_wrapper(wl->exporter);
	if (!wrap) { wl_event_queue_destroy(q); return false; }
	wl_proxy_set_queue((struct wl_proxy *)wrap, q);
	wl->exported = zxdg_exporter_v2_export_toplevel(wrap, wl->surface);
	wl_proxy_wrapper_destroy(wrap);
	if (!wl->exported) { wl_event_queue_destroy(q); return false; }
	zxdg_exported_v2_add_listener(wl->exported, &exp_l, wl);
	wl_display_roundtrip_queue(wl->display, q);
	wl_proxy_set_queue((struct wl_proxy *)wl->exported, NULL);
	wl_event_queue_destroy(q);
	if (!wl->export_handle[0]) { wl_unexport_toplevel(wl); return false; }
	int n = snprintf(out, out_sz, "wayland:%s", wl->export_handle);
	if (n < 0 || (size_t)n >= out_sz) { wl_unexport_toplevel(wl); return false; }
	return true;
}

/* --- Zero-CPU Presentation --- */
static void frame_done(void *d, struct wl_callback *cb, uint32_t t) { (void)t; struct kimv_wl *wl = d; if (wl->frame_cb == cb) wl->frame_cb = NULL; wl_callback_destroy(cb); wl->frame_pending = false; }
static const struct wl_callback_listener frame_l = { frame_done };
static void arm_frame(struct kimv_wl *wl, struct wl_surface *target) {
	D(wl->frame_cb, wl_callback_destroy); wl->frame_cb = wl_surface_frame(target);
	wl_callback_add_listener(wl->frame_cb, &frame_l, wl); wl->frame_pending = true;
}
static void set_opaque(struct kimv_wl *wl, struct wl_surface *sf, int w, int h) {
	if (w <= 0 || h <= 0) { wl_surface_set_opaque_region(sf, NULL); return; }
	struct wl_region *r = wl_compositor_create_region(wl->compositor);
	wl_region_add(r, 0, 0, w, h); wl_surface_set_opaque_region(sf, r); wl_region_destroy(r);
}
static void attach_parent(struct kimv_wl *wl, struct shm_buf *s) {
	s->busy = true; wl_surface_attach(wl->surface, s->buf, 0, 0);
	if (wl->parent_vp) {
		wp_viewport_set_source(wl->parent_vp, wl_fixed_from_int(-1), wl_fixed_from_int(-1), wl_fixed_from_int(-1), wl_fixed_from_int(-1));
		wp_viewport_set_destination(wl->parent_vp, wl->logical_w, wl->logical_h);
	}
	wl_surface_damage_buffer(wl->surface, 0, 0, s->w, s->h); set_opaque(wl, wl->surface, wl->logical_w, wl->logical_h);
}
static void update_bar(struct kimv_wl *wl, int idx, bool vis, int y_log, int ph, int lh,
                       int fs, const char *txt, int cur, const struct kimv_overlay_style *st) {
	struct sub_layer *l = &wl->layers[idx + 1]; struct bar_key *bk = &wl->bar_keys[idx];
	if (!l->surf) return;
	if (!vis || !txt || !txt[0] || wl->phys_w <= 0 || ph <= 0 || lh <= 0) { sub_detach(l, bk, true); return; }
	struct bar_key k; memset(&k, 0, sizeof(k));
	k.lw = wl->logical_w; k.lh = lh; k.pw = wl->phys_w; k.ph = ph; k.y = y_log; k.cur = cur; k.fs = fs;
	k.fg = st->text_rgb; k.bg = st->bg_rgb; k.fga = st->text_alpha; k.bga = st->bg_alpha;
	snprintf(k.text, sizeof(k.text), "%s", txt);
	if (l->attached && !memcmp(&k, bk, sizeof(k))) return;
	struct shm_buf *s = shm_pick(wl, l->slots, wl->phys_w, ph, WL_SHM_FORMAT_ARGB8888);
	if (!s) return;
	memset(s->pixels, 0, s->bytes); font_draw_bar(s->pixels, wl->phys_w, ph, 0, fs, txt, cur, k.fg, k.fga, k.bg, k.bga);
	s->busy = l->attached = true; *bk = k;
	wl_surface_attach(l->surf, s->buf, 0, 0); wp_viewport_set_destination(l->vp, wl->logical_w, lh);
	wl_subsurface_set_position(l->sub, 0, y_log); wl_surface_damage_buffer(l->surf, 0, 0, wl->phys_w, ph);
	wl_surface_commit(l->surf);
}
static inline wl_fixed_t clamp_fx(double v, wl_fixed_t lo, wl_fixed_t hi) { wl_fixed_t f = wl_fixed_from_double(v); return f < lo ? lo : (f > hi ? hi : f); }

bool wl_present(struct kimv_wl *wl, const struct kimv_image *img, const struct kimv_view *view,
                const struct kimv_overlay_style *ov, const char *ov_text,
                bool cmd_active, const char *cmd_text, int cmd_cursor) {
	if (!wl || !wl->configured || !view || wl->logical_w <= 0 || wl->logical_h <= 0) return false;
	struct kimv_viewport vp = view_calc_viewport(view, img, wl->logical_w, wl->logical_h, wl->scale_120);

	if (!wl->subcomp || !wl->viewporter || vp.needs_cpu) {
		struct shm_buf *s = shm_pick(wl, wl->parent_slots, wl->phys_w, wl->phys_h, WL_SHM_FORMAT_XRGB8888);
		if (!s) return false;
		sub_detach(&wl->layers[0], NULL, false); sub_detach(&wl->layers[1], &wl->bar_keys[0], true); sub_detach(&wl->layers[2], &wl->bar_keys[1], true);
		render_frame(s->pixels, wl->phys_w, wl->phys_h, img, view, ov, ov_text, cmd_active, cmd_text, cmd_cursor);
		wl->bg_valid = wl->configure_pending = false; attach_parent(wl, s); arm_frame(wl, wl->surface); wl_surface_commit(wl->surface);
		return true;
	}

	if (!wl->bg_valid || wl->last_bg_checks != view->bg_checks || wl->last_bg_lw != wl->logical_w ||
	    wl->last_bg_lh != wl->logical_h || (!view->bg_checks && wl->last_bg_rgb != view->bg_rgb)) {
		if (!wl->bg_valid || wl->last_bg_checks) shm_free_pair(wl->parent_slots, false); /* reclaim CPU fallback / checker */
		int bw = view->bg_checks ? wl->logical_w : 1, bh = view->bg_checks ? wl->logical_h : 1;
		struct shm_buf *bs = shm_pick(wl, wl->parent_slots, bw, bh, WL_SHM_FORMAT_XRGB8888);
		if (!bs) return false;
		if (!view->bg_checks) bs->pixels[0] = 0xFF000000u | (view->bg_rgb & 0xFFFFFFu);
		else for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++)
			bs->pixels[(size_t)y * (size_t)bw + x] = (((x >> 4) ^ (y >> 4)) & 1) ? 0xFFC0C0C0u : 0xFF808080u;
		attach_parent(wl, bs); wl->bg_valid = true; wl->last_bg_checks = view->bg_checks; wl->last_bg_rgb = view->bg_rgb;
		wl->last_bg_lw = wl->logical_w; wl->last_bg_lh = wl->logical_h;
	}
	wl->configure_pending = false;

	int fs = (ov && ov->font_scale > 0) ? (ov->font_scale > 16 ? 16 : ov->font_scale) : 1, bph = KIMV_FONT_H * fs + 8 * fs;
	int blh = (bph * 120 + wl->scale_120 / 2) / (wl->scale_120 > 0 ? wl->scale_120 : 120);
	blh = blh < 1 ? 1 : (blh > wl->logical_h ? wl->logical_h : blh);
	int ovy = (ov && ov->position_bottom) ? (wl->logical_h - blh - (cmd_active ? blh : 0)) : 0;
	static const struct kimv_overlay_style cmd_st = { .text_rgb = 0xFFFFFFu, .text_alpha = 0xFF, .bg_alpha = 0xE0 };
	static const struct kimv_overlay_style def_ov = { .text_rgb = 0xFFFFFFu, .text_alpha = 0xFF, .bg_alpha = 0xC3 };
	update_bar(wl, 0, ov && ov->visible && ov_text && ov_text[0], ovy < 0 ? 0 : ovy, bph, blh, fs, ov_text, -1, ov ? ov : &def_ov);
	update_bar(wl, 1, cmd_active && cmd_text, wl->logical_h - blh, bph, blh, fs, cmd_text, cmd_cursor, &cmd_st);

	struct sub_layer *il = &wl->layers[0];
	if (!vp.visible || !img) {
		sub_detach(il, NULL, !img);
		if (!img) { D(wl->img_buf, wl_buffer_destroy); wl->img_buf = NULL; wl->bound_img_gen = 0; }
		arm_frame(wl, wl->surface); wl_surface_commit(wl->surface); return true;
	}

	struct wl_buffer *old_b = NULL;
	if (img->gen != wl->bound_img_gen) {
		uint32_t fmt = img->fmt == KIMV_PIX_ARGB32 ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888;
		struct wl_buffer *nb = NULL;
		if (img->shm_fd >= 0 && img->pixels_bytes > 0) {
			shm_free_pair(il->slots, false);
			if (!(nb = shm_wrap_fd(wl, img->shm_fd, img->pixels_bytes, img->w, img->h, fmt))) return false;
			old_b = wl->img_buf; wl->img_buf = nb;
		} else {
			struct shm_buf *s = shm_pick(wl, il->slots, img->w, img->h, fmt);
			if (!s) return false;
			old_b = wl->img_buf; wl->img_buf = NULL;
			wl->anim_cur = (s == &il->slots[1]) ? 1 : 0; memcpy(s->pixels, img->pixels, (size_t)img->w * (size_t)img->h * 4u);
			s->busy = true; nb = s->buf;
		}
		wl->bound_img_gen = img->gen; il->attached = true;
		wl_surface_attach(il->surf, nb, 0, 0); wl_surface_damage_buffer(il->surf, 0, 0, img->w, img->h);
	} else if (!il->attached) {
		struct wl_buffer *ab = wl->img_buf ? wl->img_buf : il->slots[wl->anim_cur].buf;
		if (!ab) return false;
		if (!wl->img_buf) { il->slots[wl->anim_cur].busy = true; wl_surface_damage_buffer(il->surf, 0, 0, img->w, img->h); }
		il->attached = true; wl_surface_attach(il->surf, ab, 0, 0);
	}

	wl_fixed_t mx = wl_fixed_from_int((vp.wl_transform & 1) ? img->h : img->w), my = wl_fixed_from_int((vp.wl_transform & 1) ? img->w : img->h);
	wl_fixed_t fx0 = clamp_fx(vp.src_x, 0, mx - 1), fy0 = clamp_fx(vp.src_y, 0, my - 1);
	wl_fixed_t fx1 = clamp_fx(vp.src_x + vp.src_w, fx0 + 1, mx), fy1 = clamp_fx(vp.src_y + vp.src_h, fy0 + 1, my);
	wl_surface_set_buffer_transform(il->surf, vp.wl_transform);
	wp_viewport_set_source(il->vp, fx0, fy0, fx1 - fx0, fy1 - fy0); wp_viewport_set_destination(il->vp, vp.dst_w, vp.dst_h);
	wl_subsurface_set_position(il->sub, vp.dst_x, vp.dst_y);
	set_opaque(wl, il->surf, img->fmt == KIMV_PIX_XRGB32 ? vp.dst_w : 0, img->fmt == KIMV_PIX_XRGB32 ? vp.dst_h : 0);
	wl_surface_damage(il->surf, 0, 0, vp.dst_w, vp.dst_h);
	arm_frame(wl, il->surf); /* Occlusion-safe: attach to visible img_surf on Umbriel. */
	wl_surface_commit(il->surf); wl_surface_commit(wl->surface); D(old_b, wl_buffer_destroy);
	return true;
}

bool wl_prepare_read(struct kimv_wl *wl) {
	while (wl_display_prepare_read(wl->display) != 0) if (wl_display_dispatch_pending(wl->display) < 0) return false;
	wl->need_flush = false;
	while (wl_display_flush(wl->display) < 0) {
		if (errno == EAGAIN) { wl->need_flush = true; break; }
		wl_display_cancel_read(wl->display); return false;
	}
	return true;
}
bool wl_finish_read(struct kimv_wl *wl, bool readable, bool writable) {
	if (readable) { if (wl_display_read_events(wl->display) < 0 || wl_display_dispatch_pending(wl->display) < 0) return false; }
	else wl_display_cancel_read(wl->display);
	if (writable && wl->need_flush) {
		if (wl_display_flush(wl->display) >= 0) wl->need_flush = false;
		else if (errno != EAGAIN) return false;
	}
	return true;
}
int wl_next_repeat_ms(struct kimv_wl *wl) {
	if (!wl->repeating || wl->repeat_rate <= 0) return -1;
	int64_t diff = wl->next_repeat_ns - now_ns(), ms = diff <= 0 ? 0 : (diff + 999999LL) / 1000000LL;
	return ms > INT_MAX ? INT_MAX : (int)ms;
}
void wl_process_repeat(struct kimv_wl *wl) {
	int64_t now = wl->repeating && wl->repeat_rate > 0 ? now_ns() : 0;
	if (now && now >= wl->next_repeat_ns) { dispatch_kc(wl, wl->repeat_keycode); wl->next_repeat_ns = now + 1000000000LL / wl->repeat_rate; }
}
