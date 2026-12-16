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
	struct kimv_config cfg;
	struct kimv_list list;
	struct kimv_image img;
	struct kimv_view view;
	struct kimv_wl *wl;
	int base_font_scale, cmd_len, cmd_cursor, inotify_fd, watch_wd, ipc_fd, picker_fd;
	bool quit, dirty, has_image, cmd_mode;
	char key_seq[128], cmd_buf[512], ipc_path[108];
	int64_t next_anim_ms, slideshow_start_ms, refine_at_ms;
	double slideshow_duration;
	struct ipc_cli ipc_cli[MAX_IPC_CLIENTS];
	char *picker_buf;
	size_t picker_len, picker_cap;
};

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int min_timeout(int cur, int64_t target_ms, int64_t tnow) {
	int64_t d = target_ms - tnow;
	int ms = d <= 0 ? 0 : (d > INT_MAX ? INT_MAX : (int)d);
	return (cur < 0 || ms < cur) ? ms : cur;
}

static void fill_vars(struct app *app, struct kimv_vars *v) {
	bool sw = app->has_image && (app->img.exif_rot == 90 || app->img.exif_rot == 270);
	double el = app->slideshow_duration > 0.0 ? (double)(now_ms() - app->slideshow_start_ms) / 1000.0 : 0.0;
	*v = (struct kimv_vars){
		.pid = (int)getpid(), .current_file = list_current(&app->list),
		.scaling_mode = scaling_mode_name(app->view.scaling),
		.current_index = app->list.count ? app->list.cur + 1 : 0, .file_count = app->list.count,
		.width  = app->has_image ? (sw ? app->img.orig_h : app->img.orig_w) : 0,
		.height = app->has_image ? (sw ? app->img.orig_w : app->img.orig_h) : 0,
		.scale_pct = app->has_image ? (int)llround(app->view.scale * 100.0) : 0,
		.slideshow_duration = app->slideshow_duration, .slideshow_elapsed = el > 0.0 ? el : 0.0,
	};
}

static void update_title(struct app *app) {
	if (!app->wl) return;
	struct kimv_vars v; fill_vars(app, &v);
	char title[512];
	config_expand_vars(app->cfg.title_text, &v, title, sizeof(title));
	wl_set_title(app->wl, title[0] ? title : "kimv");
}

static void watch_current_file(struct app *app, const char *path) {
	if (app->inotify_fd < 0) return;
	if (app->watch_wd >= 0) { inotify_rm_watch(app->inotify_fd, app->watch_wd); app->watch_wd = -1; }
	if (path && path[0])
		app->watch_wd = inotify_add_watch(app->inotify_fd, path, IN_CLOSE_WRITE | IN_MOVE_SELF);
}

static void load_current_image(struct app *app, bool preserve_view) {
	int tw = app->wl ? wl_phys_width(app->wl) : app->cfg.width;
	int th = app->wl ? wl_phys_height(app->wl) : app->cfg.height;
	if (tw <= 0) tw = app->cfg.width;
	if (th <= 0) th = app->cfg.height;

	if (preserve_view) {
		const char *path = list_current(&app->list);
		struct kimv_image tmp;
		if (!path || !image_load(&tmp, path, tw, th)) return;
		image_free(&app->img); app->img = tmp; app->has_image = true;
		watch_current_file(app, path);
		app->next_anim_ms = (app->img.is_animated && app->img.playing) ? now_ms() + app->img.frame_delay_ms : 0;
		app->dirty = true; update_title(app); return;
	}

	image_free(&app->img); app->has_image = false; app->next_anim_ms = app->refine_at_ms = 0;
	while (app->list.count > 0) {
		if (app->list.cur >= app->list.count) app->list.cur = app->list.count - 1;
		const char *path = list_current(&app->list);
		if (path && image_load(&app->img, path, tw, th)) {
			app->has_image = true; watch_current_file(app, path);
			app->view.rotation = 0.0; app->view.flip_h = app->view.flip_v = false;
			view_reset(&app->view, &app->img, tw, th);
			app->next_anim_ms = (app->img.is_animated && app->img.playing) ? now_ms() + app->img.frame_delay_ms : 0;
			app->slideshow_start_ms = now_ms(); break;
		}
		fprintf(stderr, "kimv: failed to load '%s'\n", path ? path : "");
		if (!list_remove_index(&app->list, app->list.cur)) break;
	}
	if (!app->has_image) watch_current_file(app, NULL);
	app->dirty = true; update_title(app);
}

static void open_uri_list(struct app *app, const char *data, size_t len) {
	struct kimv_list dropped; list_init(&dropped);
	size_t added = list_add_uri_list(&dropped, data, len, app->cfg.recursive);
	if (added == 0) { list_free(&dropped); return; }
	if (added == 1 && app->cfg.browse_directory) {
		list_clear(&app->list);
		list_add_with_siblings(&app->list, dropped.items[0], app->cfg.recursive);
	} else {
		size_t first = app->list.count;
		for (size_t i = 0; i < dropped.count; i++) list_add_path(&app->list, dropped.items[i], false);
		if (app->list.count > first) app->list.cur = first;
	}
	list_free(&dropped); load_current_image(app, false);
}

/* --- Non-blocking Ctrl+O XDG Portal File Picker (child-only dlopen) --- */
struct portal_ctx {
	int wfd; bool done;
	int (*read)(void *, const char *, ...);
	int (*enter_c)(void *, char, const char *);
	int (*exit_c)(void *);
	int (*skip)(void *, const char *);
};

static int portal_resp_cb(void *msg, void *ud, void *err) {
	(void)err; struct portal_ctx *c = ud; uint32_t resp = 1;
	if (c->read(msg, "u", &resp) >= 0 && resp == 0 && c->enter_c(msg, 'a', "{sv}") > 0) {
		while (c->enter_c(msg, 'e', "sv") > 0) {
			const char *k = NULL, *uri = NULL;
			if (c->read(msg, "s", &k) >= 0 && k && !strcmp(k, "uris") &&
			    c->enter_c(msg, 'v', "as") > 0 && c->enter_c(msg, 'a', "s") > 0) {
				while (c->read(msg, "s", &uri) > 0 && uri && uri[0]) {
					for (size_t o = 0, n = strlen(uri); o < n; ) {
						ssize_t w = write(c->wfd, uri + o, n - o);
						if (w < 0) { if (errno == EINTR) continue; break; }
						o += (size_t)w;
					}
					if (write(c->wfd, "\n", 1) < 0) break;
				}
				c->exit_c(msg); c->exit_c(msg);
			} else c->skip(msg, "v");
			c->exit_c(msg);
		}
		c->exit_c(msg);
	}
	c->done = true; return 0;
}

static _Noreturn void picker_child(int wfd, const char *init_dir) {
	signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
	static const char *const libs[] = { "libsystemd.so.0", "libelogind.so.0", "libbasu.so.0" };
	void *dl = NULL, *bus = NULL, *m = NULL, *reply = NULL; const char *uniq = NULL;
	for (size_t i = 0; i < 3 && !dl; i++) dl = dlopen(libs[i], RTLD_LAZY);
	if (dl) {
		int (*open_u)(void **) = dlsym(dl, "sd_bus_open_user"), (*get_u)(void *, const char **) = dlsym(dl, "sd_bus_get_unique_name");
		int (*match)(void *, void **, const char *, const char *, const char *, const char *, int (*)(void *, void *, void *), void *) = dlsym(dl, "sd_bus_match_signal");
		int (*mkcall)(void *, void **, const char *, const char *, const char *, const char *) = dlsym(dl, "sd_bus_message_new_method_call");
		int (*app_m)(void *, const char *, ...) = dlsym(dl, "sd_bus_message_append"), (*app_a)(void *, char, const void *, size_t) = dlsym(dl, "sd_bus_message_append_array");
		int (*oc)(void *, char, const char *) = dlsym(dl, "sd_bus_message_open_container"), (*cc)(void *) = dlsym(dl, "sd_bus_message_close_container");
		int (*call)(void *, void *, uint64_t, void *, void **) = dlsym(dl, "sd_bus_call"), (*gfd)(void *) = dlsym(dl, "sd_bus_get_fd");
		int (*gev)(void *) = dlsym(dl, "sd_bus_get_events"), (*proc)(void *, void **) = dlsym(dl, "sd_bus_process"), (*fl)(void *) = dlsym(dl, "sd_bus_flush");
		void *(*munref)(void *) = dlsym(dl, "sd_bus_message_unref"), *(*bclose)(void *) = dlsym(dl, "sd_bus_flush_close_unref");
		struct portal_ctx c = { wfd, false, dlsym(dl, "sd_bus_message_read"), dlsym(dl, "sd_bus_message_enter_container"),
		                        dlsym(dl, "sd_bus_message_exit_container"), dlsym(dl, "sd_bus_message_skip") };
		if (open_u && get_u && match && mkcall && app_m && app_a && oc && cc && call && gfd && gev && proc && fl && munref && bclose &&
		    c.read && c.enter_c && c.exit_c && c.skip && open_u(&bus) >= 0 && get_u(bus, &uniq) >= 0 && uniq) {
			char san[64], tok[32], req[160], absd[PATH_MAX]; size_t si = 0;
			for (const char *p = *uniq == ':' ? uniq + 1 : uniq; *p && si + 1 < sizeof(san); p++) san[si++] = *p == '.' ? '_' : *p;
			san[si] = '\0'; snprintf(tok, sizeof(tok), "kimv_%d", (int)getpid());
			snprintf(req, sizeof(req), "/org/freedesktop/portal/desktop/request/%s/%s", san, tok);
			if (match(bus, NULL, "org.freedesktop.portal.Desktop", req, "org.freedesktop.portal.Request", "Response", portal_resp_cb, &c) >= 0 &&
			    mkcall(bus, &m, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.FileChooser", "OpenFile") >= 0) {
				app_m(m, "ss", "", "Open Image"); oc(m, 'a', "{sv}");
				app_m(m, "{sv}", "handle_token", "s", tok); app_m(m, "{sv}", "multiple", "b", 1);
				oc(m, 'e', "sv"); app_m(m, "s", "filters"); oc(m, 'v', "a(sa(us))"); oc(m, 'a', "(sa(us))");
				app_m(m, "(sa(us))", "Images", 3u, (uint32_t)1, "image/*", (uint32_t)0, "*.qoi", (uint32_t)0, "*.ff");
				app_m(m, "(sa(us))", "All Files", 1u, (uint32_t)0, "*");
				cc(m); cc(m); cc(m);
				if (init_dir && init_dir[0] && realpath(init_dir, absd)) {
					oc(m, 'e', "sv"); app_m(m, "s", "current_folder"); oc(m, 'v', "ay");
					app_a(m, 'y', absd, strlen(absd) + 1); cc(m); cc(m);
				}
				cc(m);
				int r = call(bus, m, 0, NULL, &reply); munref(m);
				if (r >= 0) {
					if (reply) munref(reply);
					while (!c.done) {
						int pr = proc(bus, NULL);
						if (pr < 0) break;
						if (pr > 0) continue;
						fl(bus);
						struct pollfd fds[2] = { { gfd(bus), (short)gev(bus), 0 }, { wfd, 0, 0 } };
						if (poll(fds, 2, -1) < 0) { if (errno == EINTR) continue; break; }
						if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
					}
					bclose(bus); close(wfd); _exit(0);
				}
			}
			bclose(bus);
		}
	}
	dup2(wfd, STDOUT_FILENO); close(wfd);
	int dn = open("/dev/null", O_WRONLY);
	if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
	execlp("zenity", "zenity", "--file-selection", "--multiple", "--separator=\n", (char *)NULL);
	execlp("kdialog", "kdialog", "--getopenfilename", (init_dir && init_dir[0]) ? init_dir : ".", "--multiple", "--separate-output", (char *)NULL);
	execlp("yad", "yad", "--file", "--multiple", "--separator=\n", (char *)NULL);
	_exit(127);
}

static void start_file_picker(struct app *app) {
	if (!app->cfg.file_dialog || app->picker_fd >= 0) return;
	char dir[512] = ""; const char *cur = list_current(&app->list);
	if (cur) {
		const char *sl = strrchr(cur, '/');
		if (sl == cur) snprintf(dir, sizeof(dir), "/");
		else if (sl) snprintf(dir, sizeof(dir), "%.*s", (int)(sl - cur), cur);
		else snprintf(dir, sizeof(dir), ".");
	}
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) != 0) return;
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	pid_t pid = fork();
	if (pid < 0) { close(pfd[0]); close(pfd[1]); return; }
	if (pid == 0) { close(pfd[0]); picker_child(pfd[1], dir); }
	close(pfd[1]); app->picker_fd = pfd[0]; app->picker_len = 0;
}

static void handle_picker(struct app *app) {
	char tmp[2048];
	for (;;) {
		ssize_t n = read(app->picker_fd, tmp, sizeof(tmp));
		if (n > 0) {
			size_t need = app->picker_len + (size_t)n + 1;
			if (need <= 1024 * 1024 + 1) {
				if (need > app->picker_cap) {
					size_t nc = app->picker_cap ? app->picker_cap * 2 : 4096;
					while (nc < need) nc *= 2;
					char *nb = realloc(app->picker_buf, nc);
					if (nb) { app->picker_buf = nb; app->picker_cap = nc; }
				}
				if (app->picker_buf && need <= app->picker_cap) {
					memcpy(app->picker_buf + app->picker_len, tmp, (size_t)n);
					app->picker_len += (size_t)n;
				}
			}
			continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
		close(app->picker_fd); app->picker_fd = -1;
		if (app->picker_buf && app->picker_len > 0) open_uri_list(app, app->picker_buf, app->picker_len);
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
		char tok[1024]; size_t ti = 0; bool quoted = false;
		while (*q && !isspace((unsigned char)*q)) {
			if (*q == '\'' || *q == '"') {
				char qc = *q++; quoted = true;
				while (*q && *q != qc) {
					if (qc == '"' && *q == '\\' && q[1]) q++;
					if (ti + 1 < sizeof(tok)) tok[ti++] = *q;
					q++;
				}
				if (*q == qc) q++;
			} else {
				if (*q == '\\' && q[1]) q++;
				if (ti + 1 < sizeof(tok)) tok[ti++] = *q;
				q++;
			}
		}
		tok[ti] = '\0';
		if (!ti) continue;
		if (quoted) list_add_path(&app->list, tok, rec);
		else {
			glob_t gl;
			if (glob(tok, GLOB_TILDE | GLOB_NOCHECK, NULL, &gl) == 0) {
				for (size_t i = 0; i < gl.gl_pathc; i++) list_add_path(&app->list, gl.gl_pathv[i], rec);
				globfree(&gl);
			}
		}
	}
	if (prev == 0 && app->list.count > 0) load_current_image(app, false);
	else update_title(app);
}

static void exec_single_command(const char *raw, void *ud) {
	struct cmd_ctx *ctx = ud; struct app *app = ctx->app;
	if (!raw || !raw[0]) return;
	char buf[1024], *p = buf;
	snprintf(buf, sizeof(buf), "%s", raw);
	while (*p && isspace((unsigned char)*p)) p++;
	char *verb = p;
	while (*p && !isspace((unsigned char)*p)) p++;
	char *args = p;
	if (*p) { *p++ = '\0'; while (*p && isspace((unsigned char)*p)) p++; args = p; }

	if (ctx->depth < 2) {
		const char *al = config_resolve_alias(&app->cfg, verb);
		if (al) {
			char exp[1280];
			snprintf(exp, sizeof(exp), args[0] ? "%.255s %.1000s" : "%.1000s", al, args);
			run_command_line(app, exp, ctx->depth + 1); return;
		}
	}

	int win_w = app->wl ? wl_phys_width(app->wl) : app->cfg.width;
	int win_h = app->wl ? wl_phys_height(app->wl) : app->cfg.height;
	bool dirty = false, title = false;
	#define EQ(s) (strcmp(verb, s) == 0)

	if (EQ("quit")) app->quit = true;
	else if (EQ("next") || EQ("prev")) {
		long step = args[0] ? strtol(args, NULL, 10) : 1;
		if (step == 0) step = 1;
		if (verb[0] == 'p') step = (step == LONG_MIN) ? LONG_MAX : -step;
		if (list_move(&app->list, step)) load_current_image(app, false);
	} else if (EQ("goto")) {
		if (list_goto(&app->list, args[0] ? strtol(args, NULL, 10) : 1)) load_current_image(app, false);
	} else if (EQ("pan")) {
		double dx = 0, dy = 0;
		if (sscanf(args, "%lf %lf", &dx, &dy) == 2 && isfinite(dx) && isfinite(dy)) {
			view_pan(&app->view, dx, dy); view_clamp_pan(&app->view, &app->img, win_w, win_h); dirty = true;
		}
	} else if (EQ("zoom")) {
		if (!strcmp(args, "actual")) {
			app->view.scale = 1.0; view_center(&app->view, &app->img, win_w, win_h);
			if (app->has_image && view_needs_fullres(&app->view, &app->img))
				image_upgrade_fullres(&app->img, list_current(&app->list));
			app->refine_at_ms = 0; dirty = title = true;
		} else {
			char *end = NULL; double amt = args[0] ? strtod(args, &end) : 1.0;
			if ((!args[0] || (end && end != args)) && isfinite(amt)) {
				view_zoom(&app->view, amt, win_w, win_h, win_w * 0.5, win_h * 0.5);
				view_clamp_pan(&app->view, &app->img, win_w, win_h);
				app->refine_at_ms = now_ms() + 120; dirty = title = true;
			}
		}
	} else if (EQ("rotate")) {
		char mode[16] = ""; double deg = 0;
		if (sscanf(args, "%15s %lf", mode, &deg) == 2 && isfinite(deg) && (!strcmp(mode, "by") || !strcmp(mode, "to"))) {
			app->view.rotation = fmod((mode[0] == 'b' ? app->view.rotation : 0.0) + deg, 360.0);
			view_reset(&app->view, &app->img, win_w, win_h); dirty = title = true;
		}
	} else if (EQ("flip")) {
		if (!strcmp(args, "horizontal")) { app->view.flip_h = !app->view.flip_h; dirty = true; }
		else if (!strcmp(args, "vertical")) { app->view.flip_v = !app->view.flip_v; dirty = true; }
	} else if (EQ("open")) {
		bool rec = !strncmp(args, "-r", 2) && (!args[2] || isspace((unsigned char)args[2]));
		open_quoted_args(app, rec ? args + 2 : args, rec);
	} else if (EQ("open_dialog")) start_file_picker(app);
	else if (EQ("close")) {
		if (!strcmp(args, "all")) { list_clear(&app->list); load_current_image(app, false); }
		else if (args[0] && app->list.count > 0) {
			long idx = strtol(args, NULL, 10);
			size_t b = idx < 0 ? (size_t)(-(idx + 1)) + 1 : 0;
			size_t t = idx > 0 ? (size_t)idx - 1 : (b > 0 && b <= app->list.count ? app->list.count - b : SIZE_MAX);
			if (idx != 0 && t < app->list.count) {
				bool wc = (t == app->list.cur);
				list_remove_index(&app->list, t);
				if (wc) load_current_image(app, false); else title = true;
			}
		} else if (app->list.count > 0) { list_remove_index(&app->list, app->list.cur); load_current_image(app, false); }
	} else if (EQ("fullscreen")) { if (app->wl) wl_set_fullscreen(app->wl, !wl_is_fullscreen(app->wl)); }
	else if (EQ("overlay")) { app->cfg.overlay.visible = !app->cfg.overlay.visible; dirty = true; }
	else if (EQ("center")) { view_center(&app->view, &app->img, win_w, win_h); dirty = true; }
	else if (EQ("reset")) {
		app->view.rotation = 0.0; app->view.flip_h = app->view.flip_v = false;
		view_reset(&app->view, &app->img, win_w, win_h); dirty = title = true;
	} else if (EQ("next_frame") && app->has_image && app->img.is_animated) {
		app->img.playing = false; app->next_anim_ms = 0;
		if (image_next_frame(&app->img)) dirty = true;
	} else if (EQ("toggle_playing") && app->has_image && app->img.is_animated) {
		app->img.playing = !app->img.playing;
		app->next_anim_ms = app->img.playing ? now_ms() + app->img.frame_delay_ms : 0;
	} else if (EQ("scaling")) {
		if (!strcmp(args, "next")) app->view.scaling = (enum kimv_scaling)((app->view.scaling + 1) % KIMV_SCALE_COUNT);
		else parse_scaling_mode(args, &app->view.scaling);
		view_reset(&app->view, &app->img, win_w, win_h);
		if (app->has_image && view_needs_fullres(&app->view, &app->img))
			image_upgrade_fullres(&app->img, list_current(&app->list));
		dirty = title = true;
	} else if (EQ("upscaling")) {
		if (!strcmp(args, "next")) app->view.upscaling = (enum kimv_upscaling)((app->view.upscaling + 1) % KIMV_UPSCALE_COUNT);
		else parse_upscaling_mode(args, &app->view.upscaling);
		dirty = true;
	} else if (EQ("slideshow")) {
		char *end = NULL; double d = args[0] ? strtod(args, &end) : 0.0;
		if (args[0] && end && end != args && isfinite(d)) {
			double nv = (args[0] == '+' || args[0] == '-') ? app->slideshow_duration + d : d;
			app->slideshow_duration = nv < 0.0 ? 0.0 : (nv > 86400.0 ? 86400.0 : nv);
			app->slideshow_start_ms = now_ms(); dirty = title = true;
		}
	} else if (EQ("background")) { if (parse_bg(args, &app->view.bg_checks, &app->view.bg_rgb)) dirty = true; }
	else if (EQ("bind")) {
		char *sp = args; while (*sp && !isspace((unsigned char)*sp)) sp++;
		if (*sp) { *sp++ = '\0'; while (*sp && isspace((unsigned char)*sp)) sp++; if (args[0] && *sp) config_set_bind(&app->cfg, args, sp); }
	} else if (EQ("exec") && args[0]) {
		struct kimv_vars v; fill_vars(app, &v);
		if (fork() == 0) {
			signal(SIGCHLD, SIG_DFL); signal(SIGPIPE, SIG_DFL);
			config_export_env(&v); execl("/bin/sh", "sh", "-c", args, (char *)NULL); _exit(127);
		}
	}
	#undef EQ
	if (dirty) app->dirty = true;
	if (title) update_title(app);
}

static void run_command_line(struct app *app, const char *line, int depth) {
	struct cmd_ctx ctx = { app, depth };
	config_split_commands(line, exec_single_command, &ctx);
}

/* --- Wayland Callbacks --- */
static void cmd_reset(struct app *app, bool active) {
	app->cmd_mode = active; app->cmd_len = app->cmd_cursor = 0; app->cmd_buf[0] = '\0'; app->dirty = true;
}

static void on_key(void *ud, xkb_keysym_t sym, uint32_t utf32, bool ctrl, bool alt, bool shift) {
	struct app *app = ud;
	if (app->cmd_mode) {
		if (sym == XKB_KEY_Escape || (ctrl && (sym == XKB_KEY_c || sym == XKB_KEY_g))) { cmd_reset(app, false); return; }
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			char run[512]; snprintf(run, sizeof(run), "%s", app->cmd_buf);
			cmd_reset(app, false); if (run[0]) run_command_line(app, run, 0); return;
		}
		switch (sym) {
		case XKB_KEY_BackSpace:
			if (app->cmd_cursor > 0) {
				memmove(app->cmd_buf + app->cmd_cursor - 1, app->cmd_buf + app->cmd_cursor, (size_t)(app->cmd_len - app->cmd_cursor + 1));
				app->cmd_cursor--; app->cmd_len--; app->dirty = true;
			} return;
		case XKB_KEY_Left:  if (app->cmd_cursor > 0) { app->cmd_cursor--; app->dirty = true; } return;
		case XKB_KEY_Right: if (app->cmd_cursor < app->cmd_len) { app->cmd_cursor++; app->dirty = true; } return;
		case XKB_KEY_Home:  app->cmd_cursor = 0; app->dirty = true; return;
		case XKB_KEY_End:   app->cmd_cursor = app->cmd_len; app->dirty = true; return;
		default: break;
		}
		if (!ctrl && !alt && utf32 >= 0x20 && utf32 <= 0x7E && app->cmd_len + 1 < (int)sizeof(app->cmd_buf)) {
			memmove(app->cmd_buf + app->cmd_cursor + 1, app->cmd_buf + app->cmd_cursor, (size_t)(app->cmd_len - app->cmd_cursor + 1));
			app->cmd_buf[app->cmd_cursor++] = (char)utf32; app->cmd_len++; app->dirty = true;
		}
		return;
	}
	if (!ctrl && !alt && (sym == XKB_KEY_colon || utf32 == ':')) { app->key_seq[0] = '\0'; cmd_reset(app, true); return; }
	if (sym == XKB_KEY_Escape) { app->key_seq[0] = '\0'; return; }

	char tok[64];
	if (!config_format_key(sym, ctrl, alt, shift, tok, sizeof(tok))) return;
	size_t clen = strlen(app->key_seq), tlen = strlen(tok);
	if (clen + tlen + 1 >= sizeof(app->key_seq)) { app->key_seq[0] = '\0'; clen = 0; }
	memcpy(app->key_seq + clen, tok, tlen + 1);

	const char *cmd = NULL;
	enum key_match_result res = config_match_key(&app->cfg, app->key_seq, &cmd);
	if (res == KEY_MATCH_EXACT && cmd) { app->key_seq[0] = '\0'; run_command_line(app, cmd, 0); }
	else if (res == KEY_MATCH_NONE) {
		app->key_seq[0] = '\0';
		if (clen > 0) {
			res = config_match_key(&app->cfg, tok, &cmd);
			if (res == KEY_MATCH_EXACT && cmd) run_command_line(app, cmd, 0);
			else if (res == KEY_MATCH_PREFIX) snprintf(app->key_seq, sizeof(app->key_seq), "%s", tok);
		}
	}
}

static void on_pointer_drag(void *ud, double dx, double dy) {
	struct app *app = ud;
	view_pan(&app->view, dx, dy);
	view_clamp_pan(&app->view, &app->img, wl_phys_width(app->wl), wl_phys_height(app->wl));
	app->dirty = true;
}

static void on_pointer_scroll(void *ud, double delta, double px, double py) {
	struct app *app = ud; int w = wl_phys_width(app->wl), h = wl_phys_height(app->wl);
	view_zoom(&app->view, delta, w, h, px, py); view_clamp_pan(&app->view, &app->img, w, h);
	app->refine_at_ms = now_ms() + 120; app->dirty = true;
}

static void on_resize(void *ud, int phys_w, int phys_h, int scale_120) {
	struct app *app = ud; int auto_fs = scale_120 >= 180 ? 2 : 1;
	app->cfg.overlay.font_scale = auto_fs > app->base_font_scale ? auto_fs : app->base_font_scale;
	if (app->has_image) {
		view_reset(&app->view, &app->img, phys_w, phys_h);
		if (view_needs_fullres(&app->view, &app->img)) image_upgrade_fullres(&app->img, list_current(&app->list));
	}
	app->dirty = true; update_title(app);
}

static void on_drop(void *ud, const char *data, size_t len) { if (((struct app *)ud)->cfg.drag_and_drop) open_uri_list(ud, data, len); }
static void on_close(void *ud) { ((struct app *)ud)->quit = true; }

/* --- IPC Unix Socket & Inotify --- */
static void setup_ipc(struct app *app) {
	const char *rt = getenv("XDG_RUNTIME_DIR");
	snprintf(app->ipc_path, sizeof(app->ipc_path), "%s/kimv-%d.sock", (rt && rt[0]) ? rt : "/tmp", (int)getpid());
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return;
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", app->ipc_path);
	unlink(app->ipc_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) { close(fd); app->ipc_path[0] = '\0'; return; }
	app->ipc_fd = fd;
}

static void handle_ipc_accept(struct app *app) {
	for (int cfd; (cfd = accept4(app->ipc_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC)) >= 0; ) {
		int s = -1;
		for (int i = 0; i < MAX_IPC_CLIENTS && s < 0; i++) if (app->ipc_cli[i].fd < 0) s = i;
		if (s < 0) close(cfd); else { app->ipc_cli[s].fd = cfd; app->ipc_cli[s].len = 0; }
	}
}

static void handle_ipc_client(struct app *app, struct ipc_cli *c) {
	for (;;) {
		if (c->len + 1 >= sizeof(c->buf)) { c->buf[c->len] = '\0'; run_command_line(app, c->buf, 0); c->len = 0; }
		ssize_t n = read(c->fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
		if (n > 0) {
			c->len += (size_t)n; c->buf[c->len] = '\0';
			char *s = c->buf, *nl;
			while ((nl = strchr(s, '\n')) != NULL) { *nl = '\0'; run_command_line(app, s, 0); s = nl + 1; }
			size_t rem = c->len - (size_t)(s - c->buf);
			if (rem > 0 && s != c->buf) memmove(c->buf, s, rem);
			c->len = rem; continue;
		}
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
		if (c->len > 0) { c->buf[c->len] = '\0'; run_command_line(app, c->buf, 0); }
		close(c->fd); c->fd = -1; c->len = 0; return;
	}
}

static void handle_inotify(struct app *app) {
	char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
	bool reload = false;
	for (ssize_t n; (n = read(app->inotify_fd, buf, sizeof(buf))) > 0; )
		for (char *p = buf; p < buf + n; ) {
			const struct inotify_event *ev = (const struct inotify_event *)p;
			if (ev->wd == app->watch_wd && (ev->mask & (IN_CLOSE_WRITE | IN_MOVE_SELF))) reload = true;
			p += sizeof(*ev) + ev->len;
		}
	if (reload && app->has_image) load_current_image(app, true);
}

static void redraw(struct app *app) {
	char ov_text[512] = "", cmd_disp[520] = "";
	if (app->cfg.overlay.visible) {
		struct kimv_vars v; fill_vars(app, &v);
		config_expand_vars(app->cfg.overlay_text, &v, ov_text, sizeof(ov_text));
	}
	if (app->cmd_mode) snprintf(cmd_disp, sizeof(cmd_disp), ":%s", app->cmd_buf);
	wl_present(app->wl, app->has_image ? &app->img : NULL, &app->view,
	           &app->cfg.overlay, ov_text, app->cmd_mode, cmd_disp, app->cmd_cursor + 1);
	app->dirty = false;
}

static void print_help(void) {
	printf("kimv %s - fast, low-RAM native Wayland image viewer\nUsage: kimv [options] [paths...]\n"
	       "  -h|-v  Help/version   -b <bg>  Hex RGB or 'checks'   -c <cmd>  Startup cmd\n"
	       "  -d|-f|-l  Overlay / fullscreen / list at exit        -i <id>   Wayland app_id\n"
	       "  -n <path|idx> Start   -r|-x  Recursive / no loop     -s <mode> none|shrink|full|crop\n"
	       "  -t <sec> Slideshow    -u <m> linear|nearest_neighbour -w <t> Title  -W/-H Size\n", KIMV_VERSION);
}

int main(int argc, char **argv) {
	signal(SIGCHLD, SIG_IGN); signal(SIGPIPE, SIG_IGN);
	struct app app = { .inotify_fd = -1, .watch_wd = -1, .ipc_fd = -1, .picker_fd = -1 };
	for (int i = 0; i < MAX_IPC_CLIENTS; i++) app.ipc_cli[i].fd = -1;
	config_init(&app.cfg); config_load_default_files(&app.cfg); list_init(&app.list); view_init(&app.view);

	const char *init_cmds[32], *start_select = NULL; int init_cmd_count = 0, opt;
	while ((opt = getopt(argc, argv, "hvb:c:dfi:ln:rs:t:u:w:xW:H:")) != -1) {
		switch (opt) {
		case 'h': print_help(); config_free(&app.cfg); return 0;
		case 'v': printf("kimv %s\n", KIMV_VERSION); config_free(&app.cfg); return 0;
		case 'b': parse_bg(optarg, &app.cfg.bg_checks, &app.cfg.bg_rgb); break;
		case 'c': if (init_cmd_count < 32) init_cmds[init_cmd_count++] = optarg; break;
		case 'd': app.cfg.overlay.visible = true; break;
		case 'f': app.cfg.fullscreen = true; break;
		case 'i': snprintf(app.cfg.app_id, sizeof(app.cfg.app_id), "%s", optarg); break;
		case 'l': app.cfg.list_files_at_exit = true; break;
		case 'n': start_select = optarg; break;
		case 'r': app.cfg.recursive = true; break;
		case 's': parse_scaling_mode(optarg, &app.cfg.scaling); break;
		case 't': { char *e = NULL; double d = strtod(optarg, &e); if (e && e != optarg && isfinite(d) && d >= 0.0) app.cfg.slideshow_duration = d > 86400.0 ? 86400.0 : d; break; }
		case 'u': parse_upscaling_mode(optarg, &app.cfg.upscaling); break;
		case 'w': snprintf(app.cfg.title_text, sizeof(app.cfg.title_text), "%s", optarg); break;
		case 'x': app.cfg.loop_input = false; break;
		case 'W': { long v = strtol(optarg, NULL, 10); if (v > 0) app.cfg.width  = v > 16384 ? 16384 : (int)v; break; }
		case 'H': { long v = strtol(optarg, NULL, 10); if (v > 0) app.cfg.height = v > 16384 ? 16384 : (int)v; break; }
		default:  print_help(); config_free(&app.cfg); return 1;
		}
	}

	app.base_font_scale = app.cfg.overlay.font_scale; app.list.loop_input = app.cfg.loop_input;
	app.view.scaling = app.cfg.scaling; app.view.upscaling = app.cfg.upscaling;
	app.view.bg_checks = app.cfg.bg_checks; app.view.bg_rgb = app.cfg.bg_rgb;
	app.view.init_pan_x = app.cfg.init_pan_x; app.view.init_pan_y = app.cfg.init_pan_y;
	app.slideshow_duration = app.cfg.slideshow_duration;

	if (argc - optind == 1 && app.cfg.browse_directory && !start_select)
		list_add_with_siblings(&app.list, argv[optind], app.cfg.recursive);
	else for (int i = optind; i < argc; i++) list_add_path(&app.list, argv[i], app.cfg.recursive);
	if (optind == argc && !isatty(STDIN_FILENO)) list_add_stdin(&app.list);
	if (start_select) list_select_spec(&app.list, start_select);

	struct kimv_wl_callbacks cbs = { on_key, on_pointer_drag, on_pointer_scroll, on_drop, on_resize, on_close };
	app.wl = wl_create(app.cfg.app_id, "kimv", app.cfg.width, app.cfg.height, app.cfg.fullscreen, app.cfg.drag_and_drop, &cbs, &app);
	if (!app.wl) { list_free(&app.list); config_free(&app.cfg); return 1; }
	app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	setup_ipc(&app);

	if (app.list.count > 0) load_current_image(&app, false); else app.dirty = true;
	for (int i = 0; i < init_cmd_count && !app.quit; i++) run_command_line(&app, init_cmds[i], 0);

	while (!app.quit) {
		if (app.dirty && wl_can_draw(app.wl)) redraw(&app);
		if (!wl_prepare_read(app.wl)) break;
		if (app.dirty && wl_can_draw(app.wl)) { wl_finish_read(app.wl, false, false); continue; }

		int64_t tnow = now_ms(); int timeout = wl_next_repeat_ms(app.wl);
		if (app.refine_at_ms > 0) timeout = min_timeout(timeout, app.refine_at_ms, tnow);
		if (app.has_image && app.img.is_animated && app.img.playing && app.next_anim_ms > 0)
			timeout = min_timeout(timeout, app.next_anim_ms, tnow);
		if (app.slideshow_duration > 0.0 && app.list.count > 1)
			timeout = min_timeout(timeout, app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0), tnow);

		struct pollfd pfds[4 + MAX_IPC_CLIENTS];
		int nfds = 0, inot_i = -1, ipc_i = -1, pick_i = -1, cli_i[MAX_IPC_CLIENTS];
		pfds[nfds++] = (struct pollfd){ wl_get_fd(app.wl), (short)(POLLIN | (wl_needs_flush(app.wl) ? POLLOUT : 0)), 0 };
		if (app.inotify_fd >= 0) { inot_i = nfds; pfds[nfds++] = (struct pollfd){ app.inotify_fd, POLLIN, 0 }; }
		if (app.ipc_fd >= 0)     { ipc_i  = nfds; pfds[nfds++] = (struct pollfd){ app.ipc_fd, POLLIN, 0 }; }
		if (app.picker_fd >= 0)  { pick_i = nfds; pfds[nfds++] = (struct pollfd){ app.picker_fd, POLLIN, 0 }; }
		for (int i = 0; i < MAX_IPC_CLIENTS; i++) {
			cli_i[i] = -1;
			if (app.ipc_cli[i].fd >= 0) { cli_i[i] = nfds; pfds[nfds++] = (struct pollfd){ app.ipc_cli[i].fd, POLLIN, 0 }; }
		}

		int pr = poll(pfds, (nfds_t)nfds, timeout);
		if (pr < 0) { wl_finish_read(app.wl, false, false); if (errno != EINTR) break; continue; }
		if (!wl_finish_read(app.wl, pr > 0 && (pfds[0].revents & POLLIN), pr > 0 && (pfds[0].revents & POLLOUT))) break;
		if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) break;
		if (pr > 0) {
			if (inot_i >= 0 && (pfds[inot_i].revents & POLLIN)) handle_inotify(&app);
			if (ipc_i >= 0  && (pfds[ipc_i].revents & POLLIN))  handle_ipc_accept(&app);
			if (pick_i >= 0 && (pfds[pick_i].revents & (POLLIN | POLLHUP | POLLERR))) handle_picker(&app);
			for (int i = 0; i < MAX_IPC_CLIENTS; i++)
				if (cli_i[i] >= 0 && (pfds[cli_i[i]].revents & (POLLIN | POLLHUP | POLLERR)))
					handle_ipc_client(&app, &app.ipc_cli[i]);
		}

		wl_process_repeat(app.wl); tnow = now_ms();
		if (app.refine_at_ms > 0 && tnow >= app.refine_at_ms) {
			app.refine_at_ms = 0;
			if (app.has_image && view_needs_fullres(&app.view, &app.img)) { image_upgrade_fullres(&app.img, list_current(&app.list)); app.dirty = true; }
			update_title(&app);
		}
		if (app.has_image && app.img.is_animated && app.img.playing && app.next_anim_ms > 0 && tnow >= app.next_anim_ms) {
			if (image_next_frame(&app.img)) app.dirty = true;
			app.next_anim_ms = tnow + app.img.frame_delay_ms;
		}
		if (app.slideshow_duration > 0.0 && app.list.count > 1 &&
		    tnow >= app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0)) {
			if (list_move(&app.list, 1)) load_current_image(&app, false); else app.slideshow_start_ms = tnow;
		}
	}

	if (app.cfg.list_files_at_exit) list_print_all(&app.list);
	if (app.picker_fd >= 0) close(app.picker_fd);
	free(app.picker_buf);
	for (int i = 0; i < MAX_IPC_CLIENTS; i++) if (app.ipc_cli[i].fd >= 0) close(app.ipc_cli[i].fd);
	if (app.ipc_fd >= 0) { close(app.ipc_fd); if (app.ipc_path[0]) unlink(app.ipc_path); }
	if (app.inotify_fd >= 0) close(app.inotify_fd);
	image_free(&app.img); wl_destroy(app.wl); list_free(&app.list); config_free(&app.cfg);
	return 0;
}
