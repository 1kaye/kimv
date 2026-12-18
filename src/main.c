#include "config.h"
#include "image.h"
#include "list.h"
#include "render.h"
#include <kbit.h>

#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

#define KIMV_VERSION "0.1.0"

struct bar_key { int lw, lh, pw, ph, y, cur, fs; uint32_t fg, bg; uint8_t fga, bga; char text[528]; };
struct app {
	struct kimv_config cfg; struct kimv_list list; struct kimv_image img; struct kimv_view view;
	kbit_wl_t *wl;
	kbit_ipc_server_t ipc;
	kbit_picker_t picker;
	struct bar_key bar_keys[2];
	int base_font_scale, cmd_len, cmd_cursor, inotify_fd, watch_wd;
	bool quit, dirty, has_image, cmd_mode;
	char key_seq[128], cmd_buf[512];
	int64_t next_anim_ms, slideshow_start_ms, refine_at_ms;
	double slideshow_duration;
};

static volatile sig_atomic_t g_stop_signal = 0;
static void on_stop_signal(int sig) { (void)sig; g_stop_signal = 1; }

static int min_timeout(int cur, int64_t t, int64_t now) { int64_t d = t - now; int m = d <= 0 ? 0 : d > INT_MAX ? INT_MAX : (int)d; return cur < 0 || m < cur ? m : cur; }
static bool parse_finite(const char *s, double *out) { char *e = NULL; double d = (s && *s) ? strtod(s, &e) : NAN; return (e && e != s && isfinite(d)) ? (*out = d, true) : false; }
static void parse_dim(const char *s, int *out) { long v = strtol(s, NULL, 10); if (v > 0) *out = v > 16384 ? 16384 : (int)v; }
static void get_win_phys(const struct app *app, int *w, int *h) {
	int pw = app->cfg.width, ph = app->cfg.height;
	if (app->wl) kbit_wl_get_size(app->wl, &pw, &ph, NULL, NULL);
	if (pw <= 0) pw = app->cfg.width;
	if (ph <= 0) ph = app->cfg.height;
	*w = pw; *h = ph;
}

static void fill_vars(struct app *app, struct kimv_vars *v) {
	bool sw = app->has_image && (app->img.exif_rot == 90 || app->img.exif_rot == 270);
	double el = app->slideshow_duration > 0 ? (double)(kbit_now_ms() - app->slideshow_start_ms) / 1000.0 : 0;
	*v = (struct kimv_vars){
		.pid = (int)getpid(), .current_file = list_current(&app->list), .scaling_mode = scaling_mode_name(app->view.scaling),
		.current_index = app->list.count ? app->list.cur + 1 : 0, .file_count = app->list.count,
		.width = app->has_image ? (sw ? app->img.orig_h : app->img.orig_w) : 0,
		.height = app->has_image ? (sw ? app->img.orig_w : app->img.orig_h) : 0,
		.scale_pct = app->has_image ? (int)llround(app->view.scale * 100.0) : 0,
		.slideshow_duration = app->slideshow_duration, .slideshow_elapsed = el > 0 ? el : 0,
	};
}
static void update_title(struct app *app) {
	if (!app->wl) return;
	struct kimv_vars v; fill_vars(app, &v);
	char title[512]; config_expand_vars(app->cfg.title_text, &v, title, sizeof(title));
	kbit_wl_set_title(app->wl, *title ? title : "kimv");
}
static void watch_file(struct app *app, const char *path) {
	if (app->inotify_fd < 0) return;
	if (app->watch_wd >= 0) { inotify_rm_watch(app->inotify_fd, app->watch_wd); app->watch_wd = -1; }
	if (path && *path) app->watch_wd = inotify_add_watch(app->inotify_fd, path, IN_CLOSE_WRITE | IN_MOVE_SELF);
}

static void load_current_image(struct app *app, bool preserve_view) {
	int tw = 0, th = 0; get_win_phys(app, &tw, &th);
	const char *loaded = NULL;
	if (preserve_view) {
		const char *path = list_current(&app->list); struct kimv_image tmp;
		if (!path || !image_load(&tmp, path, tw, th)) return;
		image_free(&app->img); app->img = tmp; app->has_image = true; loaded = path;
	} else {
		image_free(&app->img); app->has_image = false; app->next_anim_ms = app->refine_at_ms = 0;
		while (app->list.count) {
			if (app->list.cur >= app->list.count) app->list.cur = app->list.count - 1;
			const char *path = list_current(&app->list);
			if (path && image_load(&app->img, path, tw, th)) {
				app->has_image = true; loaded = path; app->view.rotation = 0; app->view.flip_h = app->view.flip_v = false;
				view_reset(&app->view, &app->img, tw, th); app->slideshow_start_ms = kbit_now_ms(); break;
			}
			fprintf(stderr, "kimv: failed to load '%s'\n", path ? path : "");
			if (!list_remove_index(&app->list, app->list.cur)) break;
		}
	}
	watch_file(app, loaded);
	if (loaded) app->next_anim_ms = (app->img.is_animated && app->img.playing) ? kbit_now_ms() + app->img.frame_delay_ms : 0;
	app->dirty = true; update_title(app);
}

static void commit_opened_list(struct app *app, struct kimv_list *dr, size_t added) {
	if (!added) { list_free(dr); return; }
	if (added == 1 && app->cfg.browse_directory) { list_clear(&app->list); list_add_with_siblings(&app->list, dr->items[0], app->cfg.recursive); }
	else {
		size_t first = app->list.count;
		for (size_t i = 0; i < dr->count; i++) list_add_path(&app->list, dr->items[i], false);
		if (app->list.count > first) app->list.cur = first;
	}
	list_free(dr); load_current_image(app, false);
}
static void open_uri_list(struct app *app, const char *data, size_t len) {
	struct kimv_list dr; list_init(&dr);
	size_t added = list_add_uri_list(&dr, data, len, app->cfg.recursive);
	commit_opened_list(app, &dr, added);
}
static void open_path_list(struct app *app, const char *data) {
	if (!data || !*data) return;
	struct kimv_list dr; list_init(&dr);
	for (const char *p = data; *p; ) {
		const char *nl = strchr(p, '\n');
		size_t n = nl ? (size_t)(nl - p) : strlen(p);
		if (n > 0 && n < 4096) {
			char path[4096]; memcpy(path, p, n); path[n] = '\0';
			if (strcmp(path, "-")) list_add_path(&dr, path, app->cfg.recursive);
		}
		if (!nl) break;
		p = nl + 1;
	}
	commit_opened_list(app, &dr, dr.count);
}

/* --- Non-blocking Ctrl+O XDG Portal File Picker (via kbit_picker) --- */
static void start_file_picker(struct app *app) {
	if (!app->cfg.file_dialog || app->picker.pipe_fd >= 0) return;
	char dir[512] = ""; const char *cur = list_current(&app->list);
	if (cur) {
		const char *sl = strrchr(cur, '/');
		if (sl == cur) strcpy(dir, "/"); else if (sl) snprintf(dir, sizeof(dir), "%.*s", (int)(sl - cur), cur); else strcpy(dir, ".");
	}
	char parent_win[160] = "";
	if (app->cfg.file_dialog_floating) kbit_wl_export_toplevel(app->wl, parent_win, sizeof(parent_win));
	kbit_picker_opts_t opts = {
		.title = "Open Image", .initial_dir = dir, .parent_win = parent_win,
		.directory = false, .multiple = true, .modal = app->cfg.file_dialog_floating, .image_filter = true,
	};
	if (!kbit_picker_open(&app->picker, &opts)) kbit_wl_unexport_toplevel(app->wl);
}
static void handle_picker(struct app *app) {
	char out[65536];
	if (!kbit_picker_poll(&app->picker, out, sizeof(out))) return;
	kbit_wl_unexport_toplevel(app->wl);
	if (out[0]) open_path_list(app, out);
}

/* --- Command Execution --- */
struct cmd_ctx { struct app *app; int depth; };
static void run_command_line(struct app *app, const char *line, int depth);
static void open_quoted_args(struct app *app, const char *q, bool rec) {
	size_t prev = app->list.count;
	while (*q) {
		while (*q && isspace((unsigned char)*q)) q++;
		if (!*q) break;
		char tok[1024], qc = 0; size_t ti = 0; bool quoted = false;
		for (; *q && (qc || !isspace((unsigned char)*q)); q++) {
			if (!qc && (*q == '\'' || *q == '"')) { qc = *q; quoted = true; continue; }
			if (qc && *q == qc) { qc = 0; continue; }
			if (qc != '\'' && *q == '\\' && q[1]) q++;
			if (ti + 1 < sizeof(tok)) tok[ti++] = *q;
		}
		tok[ti] = '\0';
		if (!ti) continue;
		if (quoted) list_add_path(&app->list, tok, rec);
		else { glob_t gl; if (!glob(tok, GLOB_TILDE | GLOB_NOCHECK, NULL, &gl)) { for (size_t i = 0; i < gl.gl_pathc; i++) list_add_path(&app->list, gl.gl_pathv[i], rec); globfree(&gl); } }
	}
	if (!prev && app->list.count) load_current_image(app, false); else update_title(app);
}

static void exec_single_command(const char *raw, void *ud) {
	struct cmd_ctx *ctx = ud; struct app *app = ctx->app;
	if (!raw || !*raw) return;
	char buf[1024], *p = buf; snprintf(buf, sizeof(buf), "%s", raw);
	while (*p && isspace((unsigned char)*p)) p++;
	char *verb = p; while (*p && !isspace((unsigned char)*p)) p++;
	char *args = p; if (*p) { *p++ = '\0'; while (*p && isspace((unsigned char)*p)) p++; args = p; }
	if (ctx->depth < 2) {
		const char *al = config_resolve_alias(&app->cfg, verb);
		if (al) { char exp[1280]; snprintf(exp, sizeof(exp), *args ? "%.255s %.1000s" : "%.1000s", al, args); run_command_line(app, exp, ctx->depth + 1); return; }
	}
	int win_w = 0, win_h = 0; get_win_phys(app, &win_w, &win_h);
	bool dirty = false, title = false; double d = 0, dy = 0;
	#define EQ(s) (!strcmp(verb, s))
	if (EQ("quit")) app->quit = true;
	else if (EQ("next") || EQ("prev")) {
		long s = *args ? strtol(args, NULL, 10) : 1; if (!s) s = 1;
		if (*verb == 'p') s = s == LONG_MIN ? LONG_MAX : -s;
		if (list_move(&app->list, s)) load_current_image(app, false);
	} else if (EQ("goto")) { if (list_goto(&app->list, *args ? strtol(args, NULL, 10) : 1)) load_current_image(app, false); }
	else if (EQ("pan") && sscanf(args, "%lf %lf", &d, &dy) == 2 && isfinite(d) && isfinite(dy))
		{ view_pan(&app->view, d, dy); view_clamp_pan(&app->view, &app->img, win_w, win_h); dirty = true; }
	else if (EQ("zoom") && !strcmp(args, "actual")) {
		app->view.scale = 1.0; view_center(&app->view, &app->img, win_w, win_h);
		if (app->has_image && view_needs_fullres(&app->view, &app->img)) image_upgrade_fullres(&app->img, list_current(&app->list));
		app->refine_at_ms = 0; dirty = title = true;
	} else if (EQ("zoom") && (!*args || parse_finite(args, &d))) {
		view_zoom(&app->view, *args ? d : 1.0, win_w, win_h, win_w * 0.5, win_h * 0.5);
		view_clamp_pan(&app->view, &app->img, win_w, win_h); app->refine_at_ms = kbit_now_ms() + 120; dirty = title = true;
	} else if (EQ("rotate")) {
		char m[16] = "";
		if (sscanf(args, "%15s %lf", m, &d) == 2 && isfinite(d) && (!strcmp(m, "by") || !strcmp(m, "to")))
			{ app->view.rotation = fmod((*m == 'b' ? app->view.rotation : 0.0) + d, 360.0); view_reset(&app->view, &app->img, win_w, win_h); dirty = title = true; }
	} else if (EQ("flip") && (!strcmp(args, "horizontal") || !strcmp(args, "vertical"))) {
		if (*args == 'h') app->view.flip_h = !app->view.flip_h; else app->view.flip_v = !app->view.flip_v; dirty = true;
	} else if (EQ("open")) { bool r = !strncmp(args, "-r", 2) && (!args[2] || isspace((unsigned char)args[2])); open_quoted_args(app, r ? args + 2 : args, r); }
	else if (EQ("open_dialog")) start_file_picker(app);
	else if (EQ("close")) {
		if (!strcmp(args, "all")) { list_clear(&app->list); load_current_image(app, false); }
		else if (*args && app->list.count) {
			long idx = strtol(args, NULL, 10); size_t b = idx < 0 ? (size_t)(-(idx + 1)) + 1 : 0;
			size_t t = idx > 0 ? (size_t)idx - 1 : (b && b <= app->list.count ? app->list.count - b : SIZE_MAX);
			if (idx && t < app->list.count) { bool wc = t == app->list.cur; list_remove_index(&app->list, t); if (wc) load_current_image(app, false); else title = true; }
		} else if (app->list.count) { list_remove_index(&app->list, app->list.cur); load_current_image(app, false); }
	} else if (EQ("fullscreen") && app->wl) kbit_wl_toggle_fullscreen(app->wl);
	else if (EQ("overlay")) { app->cfg.overlay.visible = !app->cfg.overlay.visible; dirty = true; }
	else if (EQ("center")) { view_center(&app->view, &app->img, win_w, win_h); dirty = true; }
	else if (EQ("reset")) { app->view.rotation = 0; app->view.flip_h = app->view.flip_v = false; view_reset(&app->view, &app->img, win_w, win_h); dirty = title = true; }
	else if (EQ("next_frame") && app->has_image && app->img.is_animated) { app->img.playing = false; app->next_anim_ms = 0; if (image_next_frame(&app->img)) dirty = true; }
	else if (EQ("toggle_playing") && app->has_image && app->img.is_animated) { app->img.playing = !app->img.playing; app->next_anim_ms = app->img.playing ? kbit_now_ms() + app->img.frame_delay_ms : 0; }
	else if (EQ("scaling")) {
		if (!strcmp(args, "next")) app->view.scaling = (enum kimv_scaling)((app->view.scaling + 1) % KIMV_SCALE_COUNT); else parse_scaling_mode(args, &app->view.scaling);
		view_reset(&app->view, &app->img, win_w, win_h);
		if (app->has_image && view_needs_fullres(&app->view, &app->img)) image_upgrade_fullres(&app->img, list_current(&app->list));
		dirty = title = true;
	} else if (EQ("upscaling")) {
		if (!strcmp(args, "next")) app->view.upscaling = (enum kimv_upscaling)((app->view.upscaling + 1) % KIMV_UPSCALE_COUNT); else parse_upscaling_mode(args, &app->view.upscaling);
		dirty = true;
	} else if (EQ("slideshow") && parse_finite(args, &d)) {
		double nv = (*args == '+' || *args == '-') ? app->slideshow_duration + d : d;
		app->slideshow_duration = nv < 0 ? 0 : (nv > 86400 ? 86400 : nv); app->slideshow_start_ms = kbit_now_ms(); dirty = title = true;
	} else if (EQ("background") && parse_bg(args, &app->view.bg_checks, &app->view.bg_rgb)) dirty = true;
	else if (EQ("bind")) {
		char *sp = args; while (*sp && !isspace((unsigned char)*sp)) sp++;
		if (*sp) { *sp++ = '\0'; while (*sp && isspace((unsigned char)*sp)) sp++; if (*args && *sp) config_set_bind(&app->cfg, args, sp); }
	} else if (EQ("exec") && *args) {
		struct kimv_vars v; fill_vars(app, &v);
		if (fork() == 0) { signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL); config_export_env(&v); execl("/bin/sh", "sh", "-c", args, (char *)NULL); _exit(127); }
	}
	#undef EQ
	if (dirty) app->dirty = true;
	if (title) update_title(app);
}
static void run_command_line(struct app *app, const char *line, int depth) { struct cmd_ctx ctx = { app, depth }; config_split_commands(line, exec_single_command, &ctx); }
static void on_ipc_line(const char *line, void *ud) { run_command_line(ud, line, 0); }

/* --- Wayland Callbacks --- */
static void cmd_reset(struct app *a, bool on) { a->cmd_mode = on; a->cmd_len = a->cmd_cursor = 0; a->cmd_buf[0] = '\0'; a->dirty = true; }
static void on_key(void *ud, uint32_t sym, uint32_t utf32, uint32_t mods, const char *utf8) {
	(void)utf8; struct app *app = ud;
	bool ctrl = (mods & KBIT_MOD_CTRL) != 0, alt = (mods & KBIT_MOD_ALT) != 0, shift = (mods & KBIT_MOD_SHIFT) != 0;
	if (app->cmd_mode) {
		if (sym == XKB_KEY_Escape || (ctrl && (sym == XKB_KEY_c || sym == XKB_KEY_g))) { cmd_reset(app, false); return; }
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { char r[512]; snprintf(r, sizeof(r), "%s", app->cmd_buf); cmd_reset(app, false); if (*r) run_command_line(app, r, 0); return; }
		if (sym == XKB_KEY_BackSpace && app->cmd_cursor > 0) {
			memmove(app->cmd_buf + app->cmd_cursor - 1, app->cmd_buf + app->cmd_cursor, (size_t)(app->cmd_len - app->cmd_cursor + 1));
			app->cmd_cursor--; app->cmd_len--; app->dirty = true;
		} else if (sym == XKB_KEY_Left || sym == XKB_KEY_Right || sym == XKB_KEY_Home || sym == XKB_KEY_End) {
			app->cmd_cursor = sym == XKB_KEY_Home ? 0 : sym == XKB_KEY_End ? app->cmd_len
			                : sym == XKB_KEY_Left ? (app->cmd_cursor > 0 ? app->cmd_cursor - 1 : 0)
			                : (app->cmd_cursor < app->cmd_len ? app->cmd_cursor + 1 : app->cmd_len);
			app->dirty = true;
		} else if (!ctrl && !alt && utf32 >= 0x20 && utf32 <= 0x7E && app->cmd_len + 1 < (int)sizeof(app->cmd_buf)) {
			memmove(app->cmd_buf + app->cmd_cursor + 1, app->cmd_buf + app->cmd_cursor, (size_t)(app->cmd_len - app->cmd_cursor + 1));
			app->cmd_buf[app->cmd_cursor++] = (char)utf32; app->cmd_len++; app->dirty = true;
		}
		return;
	}
	if (!ctrl && !alt && (sym == XKB_KEY_colon || utf32 == ':')) { app->key_seq[0] = '\0'; cmd_reset(app, true); return; }
	if (sym == XKB_KEY_Escape) { app->key_seq[0] = '\0'; return; }
	char tok[64]; if (!config_format_key((xkb_keysym_t)sym, ctrl, alt, shift, tok, sizeof(tok))) return;
	size_t clen = strlen(app->key_seq), tlen = strlen(tok);
	if (clen + tlen + 1 >= sizeof(app->key_seq)) { app->key_seq[0] = '\0'; clen = 0; }
	memcpy(app->key_seq + clen, tok, tlen + 1);
	const char *cmd = NULL; enum key_match_result res = config_match_key(&app->cfg, app->key_seq, &cmd);
	if (res == KEY_MATCH_EXACT && cmd) { app->key_seq[0] = '\0'; run_command_line(app, cmd, 0); }
	else if (res == KEY_MATCH_NONE) {
		app->key_seq[0] = '\0';
		if (clen && (res = config_match_key(&app->cfg, tok, &cmd)) == KEY_MATCH_EXACT && cmd) run_command_line(app, cmd, 0);
		else if (clen && res == KEY_MATCH_PREFIX) snprintf(app->key_seq, sizeof(app->key_seq), "%s", tok);
	}
}
static void on_pointer_drag(void *ud, double dx, double dy) {
	struct app *a = ud; int w = 0, h = 0; get_win_phys(a, &w, &h);
	view_pan(&a->view, dx, dy); view_clamp_pan(&a->view, &a->img, w, h); a->dirty = true;
}
static void on_pointer_scroll(void *ud, double delta_y, double px, double py) {
	struct app *a = ud; double d = -delta_y;
	d = d > 1.5 ? 1.5 : (d < -1.5 ? -1.5 : d);
	if (d == 0.0) return;
	int w = 0, h = 0; get_win_phys(a, &w, &h);
	view_zoom(&a->view, d, w, h, px, py); view_clamp_pan(&a->view, &a->img, w, h);
	a->refine_at_ms = kbit_now_ms() + 120; a->dirty = true;
}
static void on_resize(void *ud, int pw, int ph, int s120, int ui_scale) {
	(void)ui_scale; struct app *a = ud; int afs = s120 >= 180 ? 2 : 1;
	a->cfg.overlay.font_scale = afs > a->base_font_scale ? afs : a->base_font_scale;
	if (a->has_image) { view_reset(&a->view, &a->img, pw, ph); if (view_needs_fullres(&a->view, &a->img)) image_upgrade_fullres(&a->img, list_current(&a->list)); }
	a->dirty = true; update_title(a);
}
static void on_drop(void *ud, const char *d, size_t n) { if (((struct app *)ud)->cfg.drag_and_drop) open_uri_list(ud, d, n); }
static void on_close(void *ud) { ((struct app *)ud)->quit = true; }

/* --- Zero-CPU Presentation (via kbit_wl subsurface stack) --- */
static void update_bar(struct app *app, int idx, bool vis, int lw, int pw, int y_log, int ph, int lh,
                       int fs, const char *txt, int cur, const struct kimv_overlay_style *st) {
	struct bar_key *bk = &app->bar_keys[idx];
	if (!vis || !txt || !txt[0] || pw <= 0 || ph <= 0 || lh <= 0) {
		kbit_wl_sub_hide_overlay(app->wl, idx);
		memset(bk, 0, sizeof(*bk));
		return;
	}
	struct bar_key k; memset(&k, 0, sizeof(k));
	k.lw = lw; k.lh = lh; k.pw = pw; k.ph = ph; k.y = y_log; k.cur = cur; k.fs = fs;
	k.fg = st->text_rgb; k.bg = st->bg_rgb; k.fga = st->text_alpha; k.bga = st->bg_alpha;
	snprintf(k.text, sizeof(k.text), "%s", txt);
	if (kbit_wl_sub_overlay_attached(app->wl, idx) && !memcmp(&k, bk, sizeof(k))) return;
	uint32_t *px = kbit_wl_sub_begin_overlay(app->wl, idx, pw, ph, NULL);
	if (!px) return;
	kbit_font_draw_bar(px, pw, ph, 0, fs, txt, cur, k.fg, k.fga, k.bg, k.bga);
	if (kbit_wl_sub_commit_overlay(app->wl, idx, 0, y_log, lw, lh)) *bk = k;
}

static void redraw(struct app *app) {
	if (!app->wl || !kbit_wl_is_configured(app->wl)) return;
	char ov[512] = "", cmd[520] = "";
	if (app->cfg.overlay.visible) { struct kimv_vars v; fill_vars(app, &v); config_expand_vars(app->cfg.overlay_text, &v, ov, sizeof(ov)); }
	if (app->cmd_mode) snprintf(cmd, sizeof(cmd), ":%s", app->cmd_buf);

	int pw = 0, ph = 0, s120 = 120, lw = 0, lh = 0;
	kbit_wl_get_size(app->wl, &pw, &ph, &s120, NULL);
	kbit_wl_logical_size(app->wl, &lw, &lh);
	if (lw <= 0 || lh <= 0) return;

	const struct kimv_image *img = app->has_image ? &app->img : NULL;
	struct kimv_viewport vp = view_calc_viewport(&app->view, img, lw, lh, s120);

	if (!kbit_wl_has_subsurface(app->wl) || vp.needs_cpu) {
		int cw = 0, ch = 0;
		uint32_t *px = kbit_wl_sub_begin_cpu(app->wl, &cw, &ch, NULL);
		if (!px) return;
		render_frame(px, cw, ch, img, &app->view, &app->cfg.overlay, ov, app->cmd_mode, cmd, app->cmd_cursor + 1);
		memset(app->bar_keys, 0, sizeof(app->bar_keys));
		kbit_wl_sub_end_cpu(app->wl);
		app->dirty = false;
		return;
	}

	if (!kbit_wl_sub_set_bg(app->wl, app->view.bg_checks, app->view.bg_rgb)) return;

	int fs = app->cfg.overlay.font_scale > 0 ? (app->cfg.overlay.font_scale > 16 ? 16 : app->cfg.overlay.font_scale) : 1;
	int bph = KBIT_FONT_H * fs + 8 * fs;
	int blh = (bph * 120 + s120 / 2) / (s120 > 0 ? s120 : 120);
	blh = blh < 1 ? 1 : (blh > lh ? lh : blh);
	int ovy = app->cfg.overlay.position_bottom ? (lh - blh - (app->cmd_mode ? blh : 0)) : 0;
	static const struct kimv_overlay_style cmd_st = { .text_rgb = 0xFFFFFFu, .text_alpha = 0xFF, .bg_alpha = 0xE0 };
	update_bar(app, 0, app->cfg.overlay.visible && ov[0], lw, pw, ovy < 0 ? 0 : ovy, bph, blh, fs, ov, -1, &app->cfg.overlay);
	update_bar(app, 1, app->cmd_mode, lw, pw, lh - blh, bph, blh, fs, cmd, app->cmd_cursor + 1, &cmd_st);

	if (!img) {
		kbit_wl_sub_present(app->wl, NULL);
	} else if (!vp.visible) {
		kbit_wl_content_t c = { .gen = img->gen, .visible = false };
		kbit_wl_sub_present(app->wl, &c);
	} else {
		kbit_wl_content_t c = {
			.gen = img->gen, .shm_fd = img->shm_fd,
			.pixels = (const uint32_t *)(const void *)img->pixels, .bytes = img->pixels_bytes,
			.buf_w = img->w, .buf_h = img->h,
			.fmt = img->fmt == KIMV_PIX_ARGB32 ? KBIT_PIX_ARGB8888 : KBIT_PIX_XRGB8888,
			.wl_transform = vp.wl_transform,
			.src_x = vp.src_x, .src_y = vp.src_y, .src_w = vp.src_w, .src_h = vp.src_h,
			.dst_x = vp.dst_x, .dst_y = vp.dst_y, .dst_w = vp.dst_w, .dst_h = vp.dst_h,
			.visible = true,
		};
		kbit_wl_sub_present(app->wl, &c);
	}
	app->dirty = false;
}

static void handle_inotify(struct app *app) {
	char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event)))); bool reload = false;
	for (ssize_t n; (n = read(app->inotify_fd, buf, sizeof(buf))) > 0; )
		for (char *p = buf; p < buf + n; ) {
			const struct inotify_event *ev = (const struct inotify_event *)p;
			if (ev->wd == app->watch_wd && (ev->mask & (IN_CLOSE_WRITE | IN_MOVE_SELF))) reload = true;
			p += sizeof(*ev) + ev->len;
		}
	if (reload && app->has_image) load_current_image(app, true);
}

static void print_help(void) {
	printf("kimv %s - fast, low-RAM native Wayland image viewer\nUsage: kimv [options] [paths...]\n"
	       "  -h|-v Help/version  -b <bg> Hex/'checks'  -c <cmd> Startup cmd  -d|-f|-l Overlay/FS/list\n"
	       "  -i <id> app_id  -n <path|idx> Start  -r|-x Rec/no-loop  -s <m> Scale  -t <s> Slideshow\n"
	       "  -u <m> Upscale  -w <t> Title  -W <w> -H <h> Size\n", KIMV_VERSION);
}

int main(int argc, char **argv) {
	signal(SIGCHLD, SIG_IGN); signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_stop_signal); signal(SIGINT, on_stop_signal);
	struct app app = { .inotify_fd = -1, .watch_wd = -1 };
	kbit_ipc_server_reset(&app.ipc); kbit_picker_init(&app.picker);
	config_init(&app.cfg); config_load_default_files(&app.cfg); list_init(&app.list); view_init(&app.view);

	const char *init_cmds[32], *start_select = NULL; int init_n = 0, opt; double d;
	while ((opt = getopt(argc, argv, "hvb:c:dfi:ln:rs:t:u:w:xW:H:")) != -1) {
		switch (opt) {
		case 'h': print_help(); config_free(&app.cfg); return 0;
		case 'v': printf("kimv %s\n", KIMV_VERSION); config_free(&app.cfg); return 0;
		case 'b': parse_bg(optarg, &app.cfg.bg_checks, &app.cfg.bg_rgb); break;
		case 'c': if (init_n < 32) init_cmds[init_n++] = optarg; break;
		case 'd': case 'f': case 'l': case 'r': case 'x':
			*(opt == 'd' ? &app.cfg.overlay.visible : opt == 'f' ? &app.cfg.fullscreen :
			  opt == 'l' ? &app.cfg.list_files_at_exit : opt == 'r' ? &app.cfg.recursive : &app.cfg.loop_input) = (opt != 'x'); break;
		case 'i': snprintf(app.cfg.app_id, sizeof(app.cfg.app_id), "%s", optarg); break;
		case 'n': start_select = optarg; break;
		case 's': parse_scaling_mode(optarg, &app.cfg.scaling); break;
		case 't': if (parse_finite(optarg, &d) && d >= 0) app.cfg.slideshow_duration = d > 86400 ? 86400 : d; break;
		case 'u': parse_upscaling_mode(optarg, &app.cfg.upscaling); break;
		case 'w': snprintf(app.cfg.title_text, sizeof(app.cfg.title_text), "%s", optarg); break;
		case 'W': case 'H': parse_dim(optarg, opt == 'W' ? &app.cfg.width : &app.cfg.height); break;
		default:  print_help(); config_free(&app.cfg); return 1;
		}
	}
	app.base_font_scale = app.cfg.overlay.font_scale; app.list.loop_input = app.cfg.loop_input; app.slideshow_duration = app.cfg.slideshow_duration;
	app.view = (struct kimv_view){ .scale = 1.0, .scaling = app.cfg.scaling, .upscaling = app.cfg.upscaling,
	                               .bg_checks = app.cfg.bg_checks, .bg_rgb = app.cfg.bg_rgb, .init_pan_x = app.cfg.init_pan_x, .init_pan_y = app.cfg.init_pan_y };
	if (argc - optind == 1 && app.cfg.browse_directory && !start_select) list_add_with_siblings(&app.list, argv[optind], app.cfg.recursive);
	else for (int i = optind; i < argc; i++) list_add_path(&app.list, argv[i], app.cfg.recursive);
	if (optind == argc && !isatty(STDIN_FILENO)) list_add_stdin(&app.list);
	if (start_select) list_select_spec(&app.list, start_select);

	kbit_wl_config_t wcfg = {
		.app_id = app.cfg.app_id[0] ? app.cfg.app_id : "kimv", .title = "kimv",
		.init_w = app.cfg.width, .init_h = app.cfg.height,
		.fullscreen = app.cfg.fullscreen, .enable_dnd = app.cfg.drag_and_drop,
		.subsurface_mode = true,
	};
	kbit_wl_callbacks_t cbs = {
		.on_key = on_key, .on_pointer_drag = on_pointer_drag, .on_scroll = on_pointer_scroll,
		.on_drop = on_drop, .on_resize = on_resize, .on_close = on_close,
	};
	app.wl = kbit_wl_create(&wcfg, &cbs, &app);
	if (!app.wl) { list_free(&app.list); config_free(&app.cfg); return 1; }

	app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	char ipc_path[256];
	if (kbit_ipc_socket_path("kimv", true, ipc_path, sizeof(ipc_path))) kbit_ipc_server_init(&app.ipc, ipc_path);
	if (app.list.count) load_current_image(&app, false); else app.dirty = true;
	for (int i = 0; i < init_n && !app.quit; i++) run_command_line(&app, init_cmds[i], 0);

	while (!app.quit && !g_stop_signal) {
		if (app.dirty && kbit_wl_can_draw(app.wl)) redraw(&app);
		if (!kbit_wl_prepare_read(app.wl)) break;
		if (app.dirty && kbit_wl_can_draw(app.wl)) { kbit_wl_finish_read(app.wl, false, false); continue; }
		int64_t tnow = kbit_now_ms(); int timeout = kbit_wl_repeat_timeout_ms(app.wl);
		if (app.refine_at_ms > 0) timeout = min_timeout(timeout, app.refine_at_ms, tnow);
		if (app.has_image && app.img.is_animated && app.img.playing && app.next_anim_ms > 0) timeout = min_timeout(timeout, app.next_anim_ms, tnow);
		if (app.slideshow_duration > 0 && app.list.count > 1) timeout = min_timeout(timeout, app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0), tnow);

		struct pollfd pfds[4 + KBIT_IPC_MAX_CLIENTS] = {
			{ kbit_wl_fd(app.wl), (short)(POLLIN | (kbit_wl_needs_flush(app.wl) ? POLLOUT : 0)), 0 },
			{ app.inotify_fd, POLLIN, 0 }, { app.ipc.listen_fd, POLLIN, 0 }, { app.picker.pipe_fd, POLLIN, 0 },
		};
		for (int i = 0; i < KBIT_IPC_MAX_CLIENTS; i++) pfds[4 + i] = (struct pollfd){ app.ipc.clients[i].fd, POLLIN, 0 };
		int pr = poll(pfds, 4 + KBIT_IPC_MAX_CLIENTS, timeout);
		if (pr < 0) { kbit_wl_finish_read(app.wl, false, false); if (errno != EINTR) break; continue; }
		if (!kbit_wl_finish_read(app.wl, pr > 0 && (pfds[0].revents & POLLIN), pr > 0 && (pfds[0].revents & POLLOUT))) break;
		if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) break;
		if (pr > 0) {
			if (pfds[1].revents & POLLIN) handle_inotify(&app);
			if (pfds[2].revents & POLLIN) kbit_ipc_server_accept(&app.ipc);
			if (pfds[3].revents & (POLLIN | POLLHUP | POLLERR)) handle_picker(&app);
			for (int i = 0; i < KBIT_IPC_MAX_CLIENTS; i++)
				if (pfds[4 + i].revents & (POLLIN | POLLHUP | POLLERR)) kbit_ipc_server_read_client(&app.ipc, i, on_ipc_line, &app);
		}
		kbit_wl_repeat_tick(app.wl); tnow = kbit_now_ms();
		if (app.refine_at_ms > 0 && tnow >= app.refine_at_ms) {
			app.refine_at_ms = 0;
			if (app.has_image && view_needs_fullres(&app.view, &app.img)) { image_upgrade_fullres(&app.img, list_current(&app.list)); app.dirty = true; }
			update_title(&app);
		}
		if (app.has_image && app.img.is_animated && app.img.playing && app.next_anim_ms > 0 && tnow >= app.next_anim_ms)
			{ if (image_next_frame(&app.img)) app.dirty = true; app.next_anim_ms = tnow + app.img.frame_delay_ms; }
		if (app.slideshow_duration > 0 && app.list.count > 1 && tnow >= app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0))
			{ if (list_move(&app.list, 1)) load_current_image(&app, false); else app.slideshow_start_ms = tnow; }
	}
	if (app.cfg.list_files_at_exit) list_print_all(&app.list);
	kbit_picker_cancel(&app.picker);
	kbit_ipc_server_close(&app.ipc);
	if (app.inotify_fd >= 0) close(app.inotify_fd);
	image_free(&app.img); kbit_wl_destroy(app.wl); list_free(&app.list); config_free(&app.cfg);
	return 0;
}
