#include "config.h"
#include "image.h"
#include "list.h"
#include "render.h"
#include "wl.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define KIMV_VERSION "0.1.0"
#define MAX_IPC_CLIENTS 4

struct ipc_cli { int fd; size_t len; char buf[4096]; };
struct app {
	struct kimv_config cfg; struct kimv_list list; struct kimv_image img; struct kimv_view view;
	struct kimv_wl *wl;
	int base_font_scale, cmd_len, cmd_cursor, inotify_fd, watch_wd, ipc_fd, picker_fd;
	bool quit, dirty, has_image, cmd_mode;
	char key_seq[128], cmd_buf[512], ipc_path[108];
	int64_t next_anim_ms, slideshow_start_ms, refine_at_ms;
	double slideshow_duration;
	struct ipc_cli ipc_cli[MAX_IPC_CLIENTS];
	char *picker_buf; size_t picker_len, picker_cap;
};
static int64_t now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL; }
static int min_timeout(int cur, int64_t t, int64_t now) { int64_t d = t - now; int m = d <= 0 ? 0 : d > INT_MAX ? INT_MAX : (int)d; return cur < 0 || m < cur ? m : cur; }
static bool parse_finite(const char *s, double *out) { char *e = NULL; double d = (s && *s) ? strtod(s, &e) : NAN; return (e && e != s && isfinite(d)) ? (*out = d, true) : false; }
static void parse_dim(const char *s, int *out) { long v = strtol(s, NULL, 10); if (v > 0) *out = v > 16384 ? 16384 : (int)v; }

static void fill_vars(struct app *app, struct kimv_vars *v) {
	bool sw = app->has_image && (app->img.exif_rot == 90 || app->img.exif_rot == 270);
	double el = app->slideshow_duration > 0 ? (double)(now_ms() - app->slideshow_start_ms) / 1000.0 : 0;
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
	wl_set_title(app->wl, *title ? title : "kimv");
}
static void watch_file(struct app *app, const char *path) {
	if (app->inotify_fd < 0) return;
	if (app->watch_wd >= 0) { inotify_rm_watch(app->inotify_fd, app->watch_wd); app->watch_wd = -1; }
	if (path && *path) app->watch_wd = inotify_add_watch(app->inotify_fd, path, IN_CLOSE_WRITE | IN_MOVE_SELF);
}

static void load_current_image(struct app *app, bool preserve_view) {
	int tw = app->wl ? wl_phys_width(app->wl) : app->cfg.width, th = app->wl ? wl_phys_height(app->wl) : app->cfg.height;
	if (tw <= 0) tw = app->cfg.width;
	if (th <= 0) th = app->cfg.height;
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
				view_reset(&app->view, &app->img, tw, th); app->slideshow_start_ms = now_ms(); break;
			}
			fprintf(stderr, "kimv: failed to load '%s'\n", path ? path : "");
			if (!list_remove_index(&app->list, app->list.cur)) break;
		}
	}
	watch_file(app, loaded);
	if (loaded) app->next_anim_ms = (app->img.is_animated && app->img.playing) ? now_ms() + app->img.frame_delay_ms : 0;
	app->dirty = true; update_title(app);
}

static void open_uri_list(struct app *app, const char *data, size_t len) {
	struct kimv_list dr; list_init(&dr);
	size_t added = list_add_uri_list(&dr, data, len, app->cfg.recursive);
	if (!added) { list_free(&dr); return; }
	if (added == 1 && app->cfg.browse_directory) { list_clear(&app->list); list_add_with_siblings(&app->list, dr.items[0], app->cfg.recursive); }
	else {
		size_t first = app->list.count;
		for (size_t i = 0; i < dr.count; i++) list_add_path(&app->list, dr.items[i], false);
		if (app->list.count > first) app->list.cur = first;
	}
	list_free(&dr); load_current_image(app, false);
}

/* --- Non-blocking Ctrl+O XDG Portal File Picker (child-only dlopen) --- */
#define SD_SYMS(X) \
	X(open_u, "open_user", int (*open_u)(void **)) X(get_u, "get_unique_name", int (*get_u)(void *, const char **)) \
	X(match, "match_signal", int (*match)(void *, void **, const char *, const char *, const char *, const char *, int (*)(void *, void *, void *), void *)) \
	X(mkcall, "message_new_method_call", int (*mkcall)(void *, void **, const char *, const char *, const char *, const char *)) \
	X(append, "message_append", int (*append)(void *, const char *, ...)) X(app_arr, "message_append_array", int (*app_arr)(void *, char, const void *, size_t)) \
	X(oc, "message_open_container", int (*oc)(void *, char, const char *)) X(cc, "message_close_container", int (*cc)(void *)) \
	X(call, "call", int (*call)(void *, void *, uint64_t, void *, void **)) X(gfd, "get_fd", int (*gfd)(void *)) \
	X(gev, "get_events", int (*gev)(void *)) X(proc, "process", int (*proc)(void *, void **)) X(fl, "flush", int (*fl)(void *)) \
	X(read, "message_read", int (*read)(void *, const char *, ...)) X(ec, "message_enter_container", int (*ec)(void *, char, const char *)) \
	X(xc, "message_exit_container", int (*xc)(void *)) X(skip, "message_skip", int (*skip)(void *, const char *)) \
	X(munref, "message_unref", void *(*munref)(void *)) X(bclose, "flush_close_unref", void *(*bclose)(void *))
struct sd_api {
	#define F(f, n, decl) decl;
	SD_SYMS(F)
	#undef F
	int wfd; bool done;
};
static bool load_sd_api(void *dl, struct sd_api *a) {
	#define E(f, n, decl) { "sd_bus_" n, offsetof(struct sd_api, f) },
	static const struct { const char *name; size_t off; } syms[] = { SD_SYMS(E) };
	#undef E
	for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) { void *p = dlsym(dl, syms[i].name); if (!p) return false; memcpy((char *)a + syms[i].off, &p, sizeof(p)); }
	return true;
}
static int portal_resp_cb(void *msg, void *ud, void *err) {
	(void)err; struct sd_api *a = ud; uint32_t resp = 1;
	if (a->read(msg, "u", &resp) >= 0 && !resp && a->ec(msg, 'a', "{sv}") > 0) {
		while (a->ec(msg, 'e', "sv") > 0) {
			const char *k = NULL, *uri = NULL;
			if (a->read(msg, "s", &k) >= 0 && k && !strcmp(k, "uris") && a->ec(msg, 'v', "as") > 0 && a->ec(msg, 'a', "s") > 0) {
				while (a->read(msg, "s", &uri) > 0 && uri && *uri) dprintf(a->wfd, "%s\n", uri);
				a->xc(msg); a->xc(msg);
			} else a->skip(msg, "v");
			a->xc(msg);
		}
		a->xc(msg);
	}
	return (a->done = true, 0);
}

static _Noreturn void picker_child(int wfd, const char *init_dir, const char *parent_win, bool floating) {
	signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
	static const char *const libs[] = { "libsystemd.so.0", "libelogind.so.0", "libbasu.so.0" };
	void *dl = NULL, *bus = NULL, *m = NULL, *reply = NULL; const char *uniq = NULL;
	struct sd_api a = { .wfd = wfd };
	for (size_t i = 0; i < 3 && !dl; i++) dl = dlopen(libs[i], RTLD_LAZY);
	if (dl && load_sd_api(dl, &a) && a.open_u(&bus) >= 0 && a.get_u(bus, &uniq) >= 0 && uniq) {
		char san[64], tok[32], req[160], absd[PATH_MAX]; size_t si = 0;
		for (const char *p = *uniq == ':' ? uniq + 1 : uniq; *p && si + 1 < sizeof(san); p++) san[si++] = *p == '.' ? '_' : *p;
		san[si] = '\0'; snprintf(tok, sizeof(tok), "kimv_%d", (int)getpid());
		snprintf(req, sizeof(req), "/org/freedesktop/portal/desktop/request/%s/%s", san, tok);
		if (a.match(bus, NULL, "org.freedesktop.portal.Desktop", req, "org.freedesktop.portal.Request", "Response", portal_resp_cb, &a) >= 0 &&
		    a.mkcall(bus, &m, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.FileChooser", "OpenFile") >= 0) {
			a.append(m, "ss", parent_win ? parent_win : "", "Open Image"); a.oc(m, 'a', "{sv}");
			a.append(m, "{sv}", "handle_token", "s", tok); a.append(m, "{sv}", "multiple", "b", 1);
			a.append(m, "{sv}", "modal", "b", floating ? 1 : 0);
			a.oc(m, 'e', "sv"); a.append(m, "s", "filters"); a.oc(m, 'v', "a(sa(us))"); a.oc(m, 'a', "(sa(us))");
			a.append(m, "(sa(us))", "Images", 3u, 1u, "image/*", 0u, "*.qoi", 0u, "*.ff");
			a.append(m, "(sa(us))", "All Files", 1u, 0u, "*"); a.cc(m); a.cc(m); a.cc(m);
			if (init_dir && *init_dir && realpath(init_dir, absd)) {
				a.oc(m, 'e', "sv"); a.append(m, "s", "current_folder"); a.oc(m, 'v', "ay"); a.app_arr(m, 'y', absd, strlen(absd) + 1); a.cc(m); a.cc(m);
			}
			a.cc(m);
			int r = a.call(bus, m, 0, NULL, &reply); a.munref(m);
			if (r >= 0) {
				if (reply) a.munref(reply);
				while (!a.done) {
					int pr = a.proc(bus, NULL); if (pr < 0) break; else if (pr > 0) continue;
					a.fl(bus);
					struct pollfd fds[2] = { { a.gfd(bus), (short)a.gev(bus), 0 }, { wfd, 0, 0 } };
					if (poll(fds, 2, -1) < 0) { if (errno == EINTR) continue; break; }
					if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
				}
				a.bclose(bus); close(wfd); _exit(0);
			}
		}
		a.bclose(bus);
	}
	dup2(wfd, STDOUT_FILENO); close(wfd);
	int dn = open("/dev/null", O_WRONLY); if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
	execlp("zenity", "zenity", "--file-selection", "--multiple", "--separator=\n", (char *)NULL);
	execlp("kdialog", "kdialog", "--getopenfilename", (init_dir && *init_dir) ? init_dir : ".", "--multiple", "--separate-output", (char *)NULL);
	execlp("yad", "yad", "--file", "--multiple", "--separator=\n", (char *)NULL);
	_exit(127);
}

static void start_file_picker(struct app *app) {
	if (!app->cfg.file_dialog || app->picker_fd >= 0) return;
	char dir[512] = ""; const char *cur = list_current(&app->list);
	if (cur) {
		const char *sl = strrchr(cur, '/');
		if (sl == cur) strcpy(dir, "/"); else if (sl) snprintf(dir, sizeof(dir), "%.*s", (int)(sl - cur), cur); else strcpy(dir, ".");
	}
	char parent_win[160] = "";
	if (app->cfg.file_dialog_floating) wl_export_toplevel(app->wl, parent_win, sizeof(parent_win));
	int pfd[2]; if (pipe2(pfd, O_CLOEXEC) != 0) { wl_unexport_toplevel(app->wl); return; }
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	pid_t pid = fork();
	if (pid <= 0) {
		close(pfd[0]);
		if (!pid) picker_child(pfd[1], dir, parent_win, app->cfg.file_dialog_floating);
		close(pfd[1]); wl_unexport_toplevel(app->wl); return;
	}
	close(pfd[1]); app->picker_fd = pfd[0]; app->picker_len = 0;
}

static void handle_picker(struct app *app) {
	for (char tmp[2048]; ; ) {
		ssize_t n = read(app->picker_fd, tmp, sizeof(tmp));
		if (n > 0) {
			size_t need = app->picker_len + (size_t)n + 1;
			if (need <= 1024 * 1024 + 1 && need > app->picker_cap) {
				size_t nc = app->picker_cap ? app->picker_cap * 2 : 4096;
				while (nc < need) nc *= 2;
				char *nb = realloc(app->picker_buf, nc); if (nb) { app->picker_buf = nb; app->picker_cap = nc; }
			}
			if (app->picker_buf && need <= app->picker_cap) { memcpy(app->picker_buf + app->picker_len, tmp, (size_t)n); app->picker_len += (size_t)n; }
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
		close(app->picker_fd); app->picker_fd = -1; wl_unexport_toplevel(app->wl);
		if (app->picker_buf && app->picker_len) open_uri_list(app, app->picker_buf, app->picker_len);
		free(app->picker_buf); app->picker_buf = NULL; app->picker_len = app->picker_cap = 0; return;
	}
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
	int win_w = app->wl ? wl_phys_width(app->wl) : app->cfg.width, win_h = app->wl ? wl_phys_height(app->wl) : app->cfg.height;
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
		view_clamp_pan(&app->view, &app->img, win_w, win_h); app->refine_at_ms = now_ms() + 120; dirty = title = true;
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
	} else if (EQ("fullscreen") && app->wl) wl_set_fullscreen(app->wl, !wl_is_fullscreen(app->wl));
	else if (EQ("overlay")) { app->cfg.overlay.visible = !app->cfg.overlay.visible; dirty = true; }
	else if (EQ("center")) { view_center(&app->view, &app->img, win_w, win_h); dirty = true; }
	else if (EQ("reset")) { app->view.rotation = 0; app->view.flip_h = app->view.flip_v = false; view_reset(&app->view, &app->img, win_w, win_h); dirty = title = true; }
	else if (EQ("next_frame") && app->has_image && app->img.is_animated) { app->img.playing = false; app->next_anim_ms = 0; if (image_next_frame(&app->img)) dirty = true; }
	else if (EQ("toggle_playing") && app->has_image && app->img.is_animated) { app->img.playing = !app->img.playing; app->next_anim_ms = app->img.playing ? now_ms() + app->img.frame_delay_ms : 0; }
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
		app->slideshow_duration = nv < 0 ? 0 : (nv > 86400 ? 86400 : nv); app->slideshow_start_ms = now_ms(); dirty = title = true;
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

/* --- Wayland Callbacks --- */
static void cmd_reset(struct app *a, bool on) { a->cmd_mode = on; a->cmd_len = a->cmd_cursor = 0; a->cmd_buf[0] = '\0'; a->dirty = true; }
static void on_key(void *ud, xkb_keysym_t sym, uint32_t utf32, bool ctrl, bool alt, bool shift) {
	struct app *app = ud;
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
	char tok[64]; if (!config_format_key(sym, ctrl, alt, shift, tok, sizeof(tok))) return;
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
static void on_pointer_drag(void *ud, double dx, double dy) { struct app *a = ud; view_pan(&a->view, dx, dy); view_clamp_pan(&a->view, &a->img, wl_phys_width(a->wl), wl_phys_height(a->wl)); a->dirty = true; }
static void on_pointer_scroll(void *ud, double d, double px, double py) { struct app *a = ud; int w = wl_phys_width(a->wl), h = wl_phys_height(a->wl); view_zoom(&a->view, d, w, h, px, py); view_clamp_pan(&a->view, &a->img, w, h); a->refine_at_ms = now_ms() + 120; a->dirty = true; }
static void on_resize(void *ud, int pw, int ph, int s120) {
	struct app *a = ud; int afs = s120 >= 180 ? 2 : 1;
	a->cfg.overlay.font_scale = afs > a->base_font_scale ? afs : a->base_font_scale;
	if (a->has_image) { view_reset(&a->view, &a->img, pw, ph); if (view_needs_fullres(&a->view, &a->img)) image_upgrade_fullres(&a->img, list_current(&a->list)); }
	a->dirty = true; update_title(a);
}
static void on_drop(void *ud, const char *d, size_t n) { if (((struct app *)ud)->cfg.drag_and_drop) open_uri_list(ud, d, n); }
static void on_close(void *ud) { ((struct app *)ud)->quit = true; }

/* --- IPC Unix Socket & Inotify --- */
static void setup_ipc(struct app *app) {
	const char *rt = getenv("XDG_RUNTIME_DIR");
	snprintf(app->ipc_path, sizeof(app->ipc_path), "%s/kimv-%d.sock", (rt && *rt) ? rt : "/tmp", (int)getpid());
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0); if (fd < 0) return;
	struct sockaddr_un addr = { .sun_family = AF_UNIX }; snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", app->ipc_path);
	unlink(app->ipc_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) { close(fd); app->ipc_path[0] = '\0'; return; }
	app->ipc_fd = fd;
}
static void handle_ipc_client(struct app *app, struct ipc_cli *c) {
	for (;;) {
		if (c->len + 1 >= sizeof(c->buf)) { c->buf[c->len] = '\0'; run_command_line(app, c->buf, 0); c->len = 0; }
		ssize_t n = read(c->fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
		if (n > 0) {
			c->len += (size_t)n; c->buf[c->len] = '\0'; char *s = c->buf, *nl;
			while ((nl = strchr(s, '\n'))) { *nl = '\0'; run_command_line(app, s, 0); s = nl + 1; }
			size_t rem = c->len - (size_t)(s - c->buf);
			if (rem && s != c->buf) memmove(c->buf, s, rem);
			c->len = rem; continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
		if (c->len) { c->buf[c->len] = '\0'; run_command_line(app, c->buf, 0); }
		close(c->fd); c->fd = -1; c->len = 0; return;
	}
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
static void redraw(struct app *app) {
	char ov[512] = "", cmd[520] = "";
	if (app->cfg.overlay.visible) { struct kimv_vars v; fill_vars(app, &v); config_expand_vars(app->cfg.overlay_text, &v, ov, sizeof(ov)); }
	if (app->cmd_mode) snprintf(cmd, sizeof(cmd), ":%s", app->cmd_buf);
	wl_present(app->wl, app->has_image ? &app->img : NULL, &app->view, &app->cfg.overlay, ov, app->cmd_mode, cmd, app->cmd_cursor + 1);
	app->dirty = false;
}
static void print_help(void) {
	printf("kimv %s - fast, low-RAM native Wayland image viewer\nUsage: kimv [options] [paths...]\n"
	       "  -h|-v Help/version  -b <bg> Hex/'checks'  -c <cmd> Startup cmd  -d|-f|-l Overlay/FS/list\n"
	       "  -i <id> app_id  -n <path|idx> Start  -r|-x Rec/no-loop  -s <m> Scale  -t <s> Slideshow\n"
	       "  -u <m> Upscale  -w <t> Title  -W <w> -H <h> Size\n", KIMV_VERSION);
}

int main(int argc, char **argv) {
	signal(SIGCHLD, SIG_IGN); signal(SIGPIPE, SIG_IGN);
	struct app app = { .inotify_fd = -1, .watch_wd = -1, .ipc_fd = -1, .picker_fd = -1 };
	for (int i = 0; i < MAX_IPC_CLIENTS; i++) app.ipc_cli[i].fd = -1;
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
	struct kimv_wl_callbacks cbs = { on_key, on_pointer_drag, on_pointer_scroll, on_drop, on_resize, on_close };
	app.wl = wl_create(app.cfg.app_id, "kimv", app.cfg.width, app.cfg.height, app.cfg.fullscreen, app.cfg.drag_and_drop, &cbs, &app);
	if (!app.wl) { list_free(&app.list); config_free(&app.cfg); return 1; }
	app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC); setup_ipc(&app);
	if (app.list.count) load_current_image(&app, false); else app.dirty = true;
	for (int i = 0; i < init_n && !app.quit; i++) run_command_line(&app, init_cmds[i], 0);

	while (!app.quit) {
		if (app.dirty && wl_can_draw(app.wl)) redraw(&app);
		if (!wl_prepare_read(app.wl)) break;
		if (app.dirty && wl_can_draw(app.wl)) { wl_finish_read(app.wl, false, false); continue; }
		int64_t tnow = now_ms(); int timeout = wl_next_repeat_ms(app.wl);
		if (app.refine_at_ms > 0) timeout = min_timeout(timeout, app.refine_at_ms, tnow);
		if (app.has_image && app.img.is_animated && app.img.playing && app.next_anim_ms > 0) timeout = min_timeout(timeout, app.next_anim_ms, tnow);
		if (app.slideshow_duration > 0 && app.list.count > 1) timeout = min_timeout(timeout, app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0), tnow);

		struct pollfd pfds[4 + MAX_IPC_CLIENTS] = {
			{ wl_get_fd(app.wl), (short)(POLLIN | (wl_needs_flush(app.wl) ? POLLOUT : 0)), 0 },
			{ app.inotify_fd, POLLIN, 0 }, { app.ipc_fd, POLLIN, 0 }, { app.picker_fd, POLLIN, 0 },
		};
		for (int i = 0; i < MAX_IPC_CLIENTS; i++) pfds[4 + i] = (struct pollfd){ app.ipc_cli[i].fd, POLLIN, 0 };
		int pr = poll(pfds, 4 + MAX_IPC_CLIENTS, timeout);
		if (pr < 0) { wl_finish_read(app.wl, false, false); if (errno != EINTR) break; continue; }
		if (!wl_finish_read(app.wl, pr > 0 && (pfds[0].revents & POLLIN), pr > 0 && (pfds[0].revents & POLLOUT))) break;
		if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) break;
		if (pr > 0) {
			if (pfds[1].revents & POLLIN) handle_inotify(&app);
			if (pfds[2].revents & POLLIN)
				for (int cfd; (cfd = accept4(app.ipc_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0; ) {
					int s = -1; for (int i = 0; i < MAX_IPC_CLIENTS && s < 0; i++) if (app.ipc_cli[i].fd < 0) s = i;
					if (s < 0) close(cfd); else { app.ipc_cli[s].fd = cfd; app.ipc_cli[s].len = 0; }
				}
			if (pfds[3].revents & (POLLIN | POLLHUP | POLLERR)) handle_picker(&app);
			for (int i = 0; i < MAX_IPC_CLIENTS; i++)
				if (pfds[4 + i].revents & (POLLIN | POLLHUP | POLLERR)) handle_ipc_client(&app, &app.ipc_cli[i]);
		}
		wl_process_repeat(app.wl); tnow = now_ms();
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
	int fds[] = { app.picker_fd, app.ipc_fd, app.inotify_fd, app.ipc_cli[0].fd, app.ipc_cli[1].fd, app.ipc_cli[2].fd, app.ipc_cli[3].fd };
	for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) if (fds[i] >= 0) close(fds[i]);
	if (app.ipc_path[0]) unlink(app.ipc_path);
	free(app.picker_buf); image_free(&app.img); wl_destroy(app.wl); list_free(&app.list); config_free(&app.cfg);
	return 0;
}
