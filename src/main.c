#include "config.h"
#include "image.h"
#include "list.h"
#include "render.h"
#include "wl.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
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

struct app {
	struct kimv_config cfg;
	struct kimv_list list;
	struct kimv_image img;
	struct kimv_view view;
	struct kimv_wl *wl;

	bool quit;
	bool dirty;
	bool need_reload;
	bool has_image;
	bool view_initialized;

	/* Key chord buffer */
	char key_seq[128];

	/* Interactive ':' command mode */
	bool cmd_mode;
	char cmd_buf[512];
	int cmd_len;
	int cmd_cursor;

	/* Timers (monotonic ms) */
	int64_t next_anim_ms;
	int64_t slideshow_start_ms;
	int64_t refine_at_ms;
	double slideshow_duration;

	/* File watcher (inotify) */
	int inotify_fd;
	int watch_wd;

	/* IPC socket */
	int ipc_fd;
	char ipc_path[108];
};

static int64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void fill_vars(struct app *app, struct kimv_vars *v) {
	memset(v, 0, sizeof(*v));
	v->pid = (int)getpid();
	v->current_file = list_current(&app->list);
	v->scaling_mode = scaling_mode_name(app->view.scaling);
	v->loading = false;
	v->current_index = app->list.count > 0 ? app->list.cur + 1 : 0;
	v->file_count = app->list.count;
	v->width = app->has_image ? app->img.orig_w : 0;
	v->height = app->has_image ? app->img.orig_h : 0;
	v->scale_pct = app->has_image ? (int)llround(app->view.scale * 100.0) : 0;
	v->slideshow_duration = app->slideshow_duration;
	if (app->slideshow_duration > 0.0) {
		double el = (double)(now_ms() - app->slideshow_start_ms) / 1000.0;
		v->slideshow_elapsed = el > 0.0 ? el : 0.0;
	}
}

static void update_title(struct app *app) {
	if (!app->wl)
		return;
	struct kimv_vars v;
	fill_vars(app, &v);
	char title[512];
	config_expand_vars(app->cfg.title_text, &v, title, sizeof(title));
	wl_set_title(app->wl, title[0] ? title : "kimv");
}

static void watch_current_file(struct app *app, const char *path) {
	if (app->inotify_fd < 0)
		return;
	if (app->watch_wd >= 0) {
		inotify_rm_watch(app->inotify_fd, app->watch_wd);
		app->watch_wd = -1;
	}
	if (path && path[0]) {
		app->watch_wd = inotify_add_watch(
			app->inotify_fd, path, IN_CLOSE_WRITE | IN_MODIFY | IN_MOVE_SELF);
	}
}

static void load_current_image(struct app *app, bool preserve_view) {
	image_free(&app->img);
	app->has_image = false;
	app->next_anim_ms = 0;
	app->refine_at_ms = 0;

	/* Skip unreadable/corrupt files automatically while advancing through list. */
	int target_w = app->wl ? wl_phys_width(app->wl) : app->cfg.width;
	int target_h = app->wl ? wl_phys_height(app->wl) : app->cfg.height;
	if (target_w <= 0) target_w = app->cfg.width;
	if (target_h <= 0) target_h = app->cfg.height;

	while (app->list.count > 0) {
		const char *path = list_current(&app->list);
		if (path && image_load(&app->img, path, target_w, target_h)) {
			app->has_image = true;
			watch_current_file(app, path);
			if (!preserve_view) {
				app->view.rotation = 0.0;
				app->view.flip_h = false;
				app->view.flip_v = false;
				view_reset(&app->view, &app->img, target_w, target_h);
				app->view_initialized = true;
			}
			if (app->img.is_animated && app->img.playing)
				app->next_anim_ms = now_ms() + app->img.frame_delay_ms;
			app->slideshow_start_ms = now_ms();
			break;
		}
		fprintf(stderr, "kimv: failed to load '%s'\n", path ? path : "");
		list_remove_index(&app->list, app->list.cur);
	}

	if (!app->has_image)
		watch_current_file(app, NULL);

	app->dirty = true;
	update_title(app);
}

static void run_command_line(struct app *app, const char *line);

static void exec_single_command(const char *raw, void *ud) {
	struct app *app = (struct app *)ud;
	if (!raw || !raw[0])
		return;

	char buf[1024];
	snprintf(buf, sizeof(buf), "%s", raw);

	/* Split verb and rest of arguments */
	char *p = buf;
	while (*p && isspace((unsigned char)*p)) p++;
	char *verb = p;
	while (*p && !isspace((unsigned char)*p)) p++;
	char *args = p;
	if (*p) {
		*p++ = '\0';
		while (*p && isspace((unsigned char)*p)) p++;
		args = p;
	}

	/* Resolve one level of alias (matching imv behaviour) */
	const char *alias = config_resolve_alias(&app->cfg, verb);
	if (alias) {
		char expanded[1280];
		if (args[0])
			snprintf(expanded, sizeof(expanded), "%.255s %.1000s", alias, args);
		else
			snprintf(expanded, sizeof(expanded), "%.1000s", alias);
		/* Avoid infinite recursion if alias points to itself */
		if (strncmp(expanded, verb, strlen(verb)) != 0 ||
		    (expanded[strlen(verb)] != '\0' && !isspace((unsigned char)expanded[strlen(verb)]))) {
			run_command_line(app, expanded);
			return;
		}
	}

	int win_w = app->wl ? wl_phys_width(app->wl) : app->cfg.width;
	int win_h = app->wl ? wl_phys_height(app->wl) : app->cfg.height;

	if (strcmp(verb, "quit") == 0) {
		app->quit = true;
	} else if (strcmp(verb, "next") == 0) {
		long step = args[0] ? strtol(args, NULL, 10) : 1;
		if (step == 0) step = 1;
		if (list_move(&app->list, step))
			load_current_image(app, false);
	} else if (strcmp(verb, "prev") == 0) {
		long step = args[0] ? strtol(args, NULL, 10) : 1;
		if (step == 0) step = 1;
		if (list_move(&app->list, -step))
			load_current_image(app, false);
	} else if (strcmp(verb, "goto") == 0) {
		long idx = args[0] ? strtol(args, NULL, 10) : 1;
		if (list_goto(&app->list, idx))
			load_current_image(app, false);
	} else if (strcmp(verb, "pan") == 0) {
		double dx = 0.0, dy = 0.0;
		if (sscanf(args, "%lf %lf", &dx, &dy) == 2) {
			view_pan(&app->view, dx, dy);
			view_clamp_pan(&app->view, &app->img, win_w, win_h);
			app->refine_at_ms = now_ms() + 120;
			app->dirty = true;
		}
	} else if (strcmp(verb, "zoom") == 0) {
		if (strcmp(args, "actual") == 0) {
			app->view.scale = 1.0;
			view_center(&app->view, &app->img, win_w, win_h);
			if (app->has_image && view_needs_fullres(&app->view, &app->img))
				image_upgrade_fullres(&app->img, list_current(&app->list));
			app->refine_at_ms = 0;
		} else {
			double amt = args[0] ? atof(args) : 1.0;
			view_zoom(&app->view, amt, win_w, win_h, win_w * 0.5, win_h * 0.5);
			view_clamp_pan(&app->view, &app->img, win_w, win_h);
			app->refine_at_ms = now_ms() + 120;
		}
		app->dirty = true;
		update_title(app);
	} else if (strcmp(verb, "rotate") == 0) {
		char mode[16] = {0};
		double deg = 0.0;
		if (sscanf(args, "%15s %lf", mode, &deg) == 2) {
			if (strcmp(mode, "by") == 0)
				app->view.rotation = fmod(app->view.rotation + deg, 360.0);
			else if (strcmp(mode, "to") == 0)
				app->view.rotation = fmod(deg, 360.0);
			view_reset(&app->view, &app->img, win_w, win_h);
			app->dirty = true;
			update_title(app);
		}
	} else if (strcmp(verb, "flip") == 0) {
		if (strcmp(args, "horizontal") == 0) {
			app->view.flip_h = !app->view.flip_h;
			app->dirty = true;
		} else if (strcmp(args, "vertical") == 0) {
			app->view.flip_v = !app->view.flip_v;
			app->dirty = true;
		}
	} else if (strcmp(verb, "open") == 0) {
		bool rec = false;
		char *q = args;
		if (strncmp(q, "-r", 2) == 0 && (q[2] == '\0' || isspace((unsigned char)q[2]))) {
			rec = true;
			q += 2;
			while (*q && isspace((unsigned char)*q)) q++;
		}
		size_t prev_count = app->list.count;
		char *tok = q;
		while (*tok) {
			while (*tok && isspace((unsigned char)*tok)) tok++;
			if (!*tok) break;
			char *start = tok;
			while (*tok && !isspace((unsigned char)*tok)) tok++;
			char saved = *tok;
			*tok = '\0';
			glob_t gl;
			if (glob(start, GLOB_TILDE | GLOB_NOCHECK, NULL, &gl) == 0) {
				for (size_t i = 0; i < gl.gl_pathc; i++)
					list_add_path(&app->list, gl.gl_pathv[i], rec);
				globfree(&gl);
			}
			*tok = saved;
		}
		if (prev_count == 0 && app->list.count > 0)
			load_current_image(app, false);
		else
			update_title(app);
	} else if (strcmp(verb, "close") == 0) {
		if (strcmp(args, "all") == 0) {
			list_clear(&app->list);
			load_current_image(app, false);
		} else if (args[0]) {
			long idx = strtol(args, NULL, 10);
			if (idx != 0 && app->list.count > 0) {
				long target = idx > 0 ? idx - 1 : (long)app->list.count + idx;
				if (target >= 0 && (size_t)target < app->list.count) {
					bool was_cur = ((size_t)target == app->list.cur);
					list_remove_index(&app->list, (size_t)target);
					if (was_cur) load_current_image(app, false);
					else update_title(app);
				}
			}
		} else if (app->list.count > 0) {
			list_remove_index(&app->list, app->list.cur);
			load_current_image(app, false);
		}
	} else if (strcmp(verb, "fullscreen") == 0) {
		if (app->wl)
			wl_set_fullscreen(app->wl, !wl_is_fullscreen(app->wl));
	} else if (strcmp(verb, "overlay") == 0) {
		app->cfg.overlay.visible = !app->cfg.overlay.visible;
		app->dirty = true;
	} else if (strcmp(verb, "center") == 0) {
		view_center(&app->view, &app->img, win_w, win_h);
		app->dirty = true;
	} else if (strcmp(verb, "reset") == 0) {
		app->view.rotation = 0.0;
		app->view.flip_h = false;
		app->view.flip_v = false;
		view_reset(&app->view, &app->img, win_w, win_h);
		app->dirty = true;
		update_title(app);
	} else if (strcmp(verb, "next_frame") == 0) {
		if (app->has_image && app->img.is_animated) {
			app->img.playing = false;
			app->next_anim_ms = 0;
			if (image_next_frame(&app->img))
				app->dirty = true;
		}
	} else if (strcmp(verb, "toggle_playing") == 0) {
		if (app->has_image && app->img.is_animated) {
			app->img.playing = !app->img.playing;
			app->next_anim_ms = app->img.playing ? (now_ms() + app->img.frame_delay_ms) : 0;
		}
	} else if (strcmp(verb, "scaling") == 0) {
		if (strcmp(args, "next") == 0) {
			app->view.scaling = (enum kimv_scaling)((app->view.scaling + 1) % KIMV_SCALE_COUNT);
		} else {
			parse_scaling_mode(args, &app->view.scaling);
		}
		view_reset(&app->view, &app->img, win_w, win_h);
		if (app->has_image && view_needs_fullres(&app->view, &app->img))
			image_upgrade_fullres(&app->img, list_current(&app->list));
		app->dirty = true;
		update_title(app);
	} else if (strcmp(verb, "upscaling") == 0) {
		if (strcmp(args, "next") == 0) {
			app->view.upscaling = (enum kimv_upscaling)((app->view.upscaling + 1) % KIMV_UPSCALE_COUNT);
		} else {
			parse_upscaling_mode(args, &app->view.upscaling);
		}
		app->dirty = true;
	} else if (strcmp(verb, "slideshow") == 0) {
		if (args[0] == '+' || args[0] == '-') {
			app->slideshow_duration += atof(args);
		} else if (args[0]) {
			app->slideshow_duration = atof(args);
		}
		if (app->slideshow_duration < 0.0)
			app->slideshow_duration = 0.0;
		app->slideshow_start_ms = now_ms();
		app->dirty = true;
		update_title(app);
	} else if (strcmp(verb, "background") == 0) {
		if (strcmp(args, "checks") == 0) {
			app->view.bg_checks = true;
			app->dirty = true;
		} else if (parse_hex_rgb(args, &app->view.bg_rgb)) {
			app->view.bg_checks = false;
			app->dirty = true;
		}
	} else if (strcmp(verb, "bind") == 0) {
		char *sp = args;
		while (*sp && !isspace((unsigned char)*sp)) sp++;
		if (*sp) {
			*sp++ = '\0';
			while (*sp && isspace((unsigned char)*sp)) sp++;
			if (args[0] && *sp)
				config_set_bind(&app->cfg, args, sp);
		}
	} else if (strcmp(verb, "exec") == 0 && args[0]) {
		struct kimv_vars v;
		fill_vars(app, &v);
		pid_t pid = fork();
		if (pid == 0) {
			config_export_env(&v);
			execl("/bin/sh", "sh", "-c", args, (char *)NULL);
			_exit(127);
		}
	}
}

static void run_command_line(struct app *app, const char *line) {
	config_split_commands(line, exec_single_command, app);
}

/* --- Wayland Callbacks --- */
static void on_key(void *ud, xkb_keysym_t sym, uint32_t utf32,
                   bool ctrl, bool alt, bool shift) {
	struct app *app = (struct app *)ud;

	if (app->cmd_mode) {
		if (sym == XKB_KEY_Escape || (ctrl && (sym == XKB_KEY_c || sym == XKB_KEY_g))) {
			app->cmd_mode = false;
			app->cmd_len = 0;
			app->cmd_cursor = 0;
			app->cmd_buf[0] = '\0';
			app->dirty = true;
			return;
		}
		if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
			char to_run[512];
			snprintf(to_run, sizeof(to_run), "%s", app->cmd_buf);
			app->cmd_mode = false;
			app->cmd_len = 0;
			app->cmd_cursor = 0;
			app->cmd_buf[0] = '\0';
			app->dirty = true;
			if (to_run[0])
				run_command_line(app, to_run);
			return;
		}
		if (sym == XKB_KEY_BackSpace) {
			if (app->cmd_cursor > 0) {
				memmove(app->cmd_buf + app->cmd_cursor - 1,
				        app->cmd_buf + app->cmd_cursor,
				        (size_t)(app->cmd_len - app->cmd_cursor + 1));
				app->cmd_cursor--;
				app->cmd_len--;
				app->dirty = true;
			}
			return;
		}
		if (sym == XKB_KEY_Left && app->cmd_cursor > 0) {
			app->cmd_cursor--;
			app->dirty = true;
			return;
		}
		if (sym == XKB_KEY_Right && app->cmd_cursor < app->cmd_len) {
			app->cmd_cursor++;
			app->dirty = true;
			return;
		}
		if (sym == XKB_KEY_Home) {
			app->cmd_cursor = 0;
			app->dirty = true;
			return;
		}
		if (sym == XKB_KEY_End) {
			app->cmd_cursor = app->cmd_len;
			app->dirty = true;
			return;
		}
		if (!ctrl && !alt && utf32 >= 0x20 && utf32 <= 0x7E &&
		    app->cmd_len + 1 < (int)sizeof(app->cmd_buf)) {
			memmove(app->cmd_buf + app->cmd_cursor + 1,
			        app->cmd_buf + app->cmd_cursor,
			        (size_t)(app->cmd_len - app->cmd_cursor + 1));
			app->cmd_buf[app->cmd_cursor++] = (char)utf32;
			app->cmd_len++;
			app->dirty = true;
		}
		return;
	}

	/* Enter command mode with ':' */
	if (!ctrl && !alt && (sym == XKB_KEY_colon || utf32 == ':')) {
		app->cmd_mode = true;
		app->cmd_len = 0;
		app->cmd_cursor = 0;
		app->cmd_buf[0] = '\0';
		app->key_seq[0] = '\0';
		app->dirty = true;
		return;
	}

	if (sym == XKB_KEY_Escape) {
		app->key_seq[0] = '\0';
		return;
	}

	char tok[64];
	if (!config_format_key(sym, ctrl, alt, shift, tok, sizeof(tok)))
		return;

	size_t cur_len = strlen(app->key_seq);
	size_t tok_len = strlen(tok);
	if (cur_len + tok_len + 1 >= sizeof(app->key_seq)) {
		app->key_seq[0] = '\0';
		cur_len = 0;
	}
	memcpy(app->key_seq + cur_len, tok, tok_len + 1);

	const char *cmd = NULL;
	enum key_match_result res = config_match_key(&app->cfg, app->key_seq, &cmd);
	if (res == KEY_MATCH_EXACT && cmd) {
		app->key_seq[0] = '\0';
		run_command_line(app, cmd);
	} else if (res == KEY_MATCH_NONE) {
		/* Retry just the latest key alone in case a previous prefix was abandoned. */
		app->key_seq[0] = '\0';
		if (cur_len > 0) {
			res = config_match_key(&app->cfg, tok, &cmd);
			if (res == KEY_MATCH_EXACT && cmd) {
				run_command_line(app, cmd);
			} else if (res == KEY_MATCH_PREFIX) {
				snprintf(app->key_seq, sizeof(app->key_seq), "%s", tok);
			}
		}
	}
}

static void on_pointer_drag(void *ud, double dx, double dy) {
	struct app *app = (struct app *)ud;
	view_pan(&app->view, dx, dy);
	view_clamp_pan(&app->view, &app->img,
	               wl_phys_width(app->wl), wl_phys_height(app->wl));
	app->refine_at_ms = now_ms() + 120;
	app->dirty = true;
}

static void on_pointer_scroll(void *ud, double delta, double px, double py) {
	struct app *app = (struct app *)ud;
	int w = wl_phys_width(app->wl);
	int h = wl_phys_height(app->wl);
	view_zoom(&app->view, delta, w, h, px, py);
	view_clamp_pan(&app->view, &app->img, w, h);
	app->refine_at_ms = now_ms() + 120;
	app->dirty = true;
}

static void on_resize(void *ud, int phys_w, int phys_h, int scale_120) {
	struct app *app = (struct app *)ud;
	int auto_fscale = (scale_120 >= 180) ? 2 : 1;
	if (app->cfg.overlay.font_scale < auto_fscale)
		app->cfg.overlay.font_scale = auto_fscale;

	if (app->has_image) {
		view_reset(&app->view, &app->img, phys_w, phys_h);
		if (view_needs_fullres(&app->view, &app->img))
			image_upgrade_fullres(&app->img, list_current(&app->list));
	}
	app->dirty = true;
	update_title(app);
}

static void on_drop(void *ud, const char *data, size_t len) {
	struct app *app = (struct app *)ud;
	if (!app->cfg.drag_and_drop)
		return;
	struct kimv_list dropped;
	list_init(&dropped);
	size_t added = list_add_uri_list(&dropped, data, len, app->cfg.recursive);
	if (added == 0) {
		list_free(&dropped);
		return;
	}
	if (added == 1 && app->cfg.browse_directory) {
		list_clear(&app->list);
		list_add_with_siblings(&app->list, dropped.items[0], app->cfg.recursive);
	} else {
		size_t first_new = app->list.count;
		for (size_t i = 0; i < dropped.count; i++)
			list_add_path(&app->list, dropped.items[i], false);
		app->list.cur = first_new;
	}
	list_free(&dropped);
	load_current_image(app, false);
}

static void on_close(void *ud) {
	struct app *app = (struct app *)ud;
	app->quit = true;
}

/* --- IPC Unix Socket --- */
static void setup_ipc(struct app *app) {
	app->ipc_fd = -1;
	const char *rt = getenv("XDG_RUNTIME_DIR");
	if (!rt || !rt[0])
		rt = "/tmp";
	snprintf(app->ipc_path, sizeof(app->ipc_path), "%s/kimv-%d.sock", rt, (int)getpid());

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", app->ipc_path);
	unlink(app->ipc_path);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
		close(fd);
		app->ipc_path[0] = '\0';
		return;
	}
	app->ipc_fd = fd;
}

static void handle_ipc(struct app *app) {
	for (;;) {
		int cfd = accept4(app->ipc_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0)
			break;
		struct pollfd pfd = { .fd = cfd, .events = POLLIN };
		char buf[1024];
		ssize_t n = (poll(&pfd, 1, 50) > 0) ? read(cfd, buf, sizeof(buf) - 1) : -1;
		close(cfd);
		if (n > 0) {
			buf[n] = '\0';
			char *line = buf;
			while (line && *line) {
				char *nl = strchr(line, '\n');
				if (nl) *nl = '\0';
				run_command_line(app, line);
				line = nl ? nl + 1 : NULL;
			}
		}
	}
}

static void handle_inotify(struct app *app) {
	char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
	bool reload = false;
	for (;;) {
		ssize_t n = read(app->inotify_fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		for (char *p = buf; p < buf + n; ) {
			const struct inotify_event *ev = (const struct inotify_event *)p;
			/* Ignore IN_IGNORED emitted when inotify_rm_watch() removes the previous image watch. */
			if (ev->wd == app->watch_wd &&
			    (ev->mask & (IN_CLOSE_WRITE | IN_MODIFY | IN_MOVE_SELF)) != 0) {
				reload = true;
			}
			p += sizeof(*ev) + ev->len;
		}
	}
	if (reload && app->has_image)
		load_current_image(app, true);
}

static void redraw(struct app *app) {
	int w = 0, h = 0;
	uint32_t *dst = wl_begin_frame(app->wl, &w, &h);
	if (!dst)
		return;

	char ov_text[512] = {0};
	if (app->cfg.overlay.visible) {
		struct kimv_vars v;
		fill_vars(app, &v);
		config_expand_vars(app->cfg.overlay_text, &v, ov_text, sizeof(ov_text));
	}

	char cmd_disp[520] = {0};
	if (app->cmd_mode)
		snprintf(cmd_disp, sizeof(cmd_disp), ":%s", app->cmd_buf);

	app->view.fast_preview = (app->refine_at_ms > 0 && now_ms() < app->refine_at_ms);
	render_frame(dst, w, h,
	             app->has_image ? &app->img : NULL,
	             &app->view,
	             &app->cfg.overlay, ov_text,
	             app->cmd_mode, cmd_disp, app->cmd_cursor + 1);
	app->view.fast_preview = false;
	wl_end_frame(app->wl);
	app->dirty = false;
}

static void print_help(void) {
	printf(
		"kimv %s - fast, low-RAM native Wayland image viewer\n"
		"Usage: kimv [options] [paths...]\n\n"
		"Options:\n"
		"  -h              Show this help and quit\n"
		"  -v              Show version and quit\n"
		"  -b <bg>         Background color (6-digit hex or 'checks')\n"
		"  -c <command>    Run command on launch (repeatable)\n"
		"  -d              Start with overlay visible\n"
		"  -f              Start fullscreen\n"
		"  -i <id>         Set Wayland app_id (default: kimv)\n"
		"  -l              List open files to stdout at exit\n"
		"  -n <path|index> Start with given path or 1-based index\n"
		"  -r              Load directories recursively\n"
		"  -s <mode>       Scaling mode: none, shrink, full, crop\n"
		"  -t <seconds>    Slideshow interval in seconds\n"
		"  -u <method>     Upscaling: linear, nearest_neighbour\n"
		"  -w <title>      Window title template\n"
		"  -x              Disable looping of input paths\n"
		"  -W <width>      Initial window width\n"
		"  -H <height>     Initial window height\n",
		KIMV_VERSION);
}

int main(int argc, char **argv) {
	signal(SIGCHLD, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	struct app app;
	memset(&app, 0, sizeof(app));
	app.inotify_fd = -1;
	app.watch_wd = -1;
	app.ipc_fd = -1;

	config_init(&app.cfg);
	config_load_default_files(&app.cfg);
	list_init(&app.list);
	view_init(&app.view);

	const char *init_cmds[32];
	int init_cmd_count = 0;
	const char *start_select = NULL;

	int opt;
	while ((opt = getopt(argc, argv, "hvb:c:dfi:ln:rs:t:u:w:xW:H:")) != -1) {
		switch (opt) {
		case 'h':
			print_help();
			config_free(&app.cfg);
			return 0;
		case 'v':
			printf("kimv %s\n", KIMV_VERSION);
			config_free(&app.cfg);
			return 0;
		case 'b':
			if (strcmp(optarg, "checks") == 0) {
				app.cfg.bg_checks = true;
			} else if (parse_hex_rgb(optarg, &app.cfg.bg_rgb)) {
				app.cfg.bg_checks = false;
			}
			break;
		case 'c':
			if (init_cmd_count < 32)
				init_cmds[init_cmd_count++] = optarg;
			break;
		case 'd':
			app.cfg.overlay.visible = true;
			break;
		case 'f':
			app.cfg.fullscreen = true;
			break;
		case 'i':
			snprintf(app.cfg.app_id, sizeof(app.cfg.app_id), "%s", optarg);
			break;
		case 'l':
			app.cfg.list_files_at_exit = true;
			break;
		case 'n':
			start_select = optarg;
			break;
		case 'r':
			app.cfg.recursive = true;
			break;
		case 's':
			parse_scaling_mode(optarg, &app.cfg.scaling);
			break;
		case 't':
			app.cfg.slideshow_duration = atof(optarg);
			if (app.cfg.slideshow_duration < 0.0)
				app.cfg.slideshow_duration = 0.0;
			break;
		case 'u':
			parse_upscaling_mode(optarg, &app.cfg.upscaling);
			break;
		case 'w':
			snprintf(app.cfg.title_text, sizeof(app.cfg.title_text), "%s", optarg);
			break;
		case 'x':
			app.cfg.loop_input = false;
			break;
		case 'W': {
			int w = atoi(optarg);
			if (w > 0) app.cfg.width = w;
			break;
		}
		case 'H': {
			int h = atoi(optarg);
			if (h > 0) app.cfg.height = h;
			break;
		}
		default:
			print_help();
			config_free(&app.cfg);
			return 1;
		}
	}

	app.list.loop_input = app.cfg.loop_input;
	app.view.scaling = app.cfg.scaling;
	app.view.upscaling = app.cfg.upscaling;
	app.view.bg_checks = app.cfg.bg_checks;
	app.view.bg_rgb = app.cfg.bg_rgb;
	app.view.init_pan_x = app.cfg.init_pan_x;
	app.view.init_pan_y = app.cfg.init_pan_y;
	app.slideshow_duration = app.cfg.slideshow_duration;

	if (argc - optind == 1 && app.cfg.browse_directory && !start_select) {
		list_add_with_siblings(&app.list, argv[optind], app.cfg.recursive);
	} else {
		for (int i = optind; i < argc; i++)
			list_add_path(&app.list, argv[i], app.cfg.recursive);
	}
	if (optind == argc && !isatty(STDIN_FILENO))
		list_add_stdin(&app.list);
	if (start_select)
		list_select_spec(&app.list, start_select);

	struct kimv_wl_callbacks cbs = {
		.on_key = on_key,
		.on_pointer_drag = on_pointer_drag,
		.on_pointer_scroll = on_pointer_scroll,
		.on_drop = on_drop,
		.on_resize = on_resize,
		.on_close = on_close,
	};

	app.wl = wl_create(app.cfg.app_id, "kimv",
	                   app.cfg.width, app.cfg.height, app.cfg.fullscreen,
	                   app.cfg.drag_and_drop, &cbs, &app);
	if (!app.wl) {
		list_free(&app.list);
		config_free(&app.cfg);
		return 1;
	}

	app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	setup_ipc(&app);

	for (int i = 0; i < init_cmd_count; i++)
		run_command_line(&app, init_cmds[i]);

	if (app.list.count > 0 && !app.quit)
		load_current_image(&app, false);
	else
		app.dirty = true;

	while (!app.quit) {
		if (app.dirty && wl_can_draw(app.wl))
			redraw(&app);

		if (!wl_prepare_read(app.wl))
			break;
		/* If wl_prepare_read dispatched frame_done/release/input, redraw immediately before polling. */
		if (app.dirty && wl_can_draw(app.wl)) {
			wl_finish_read(app.wl, false);
			continue;
		}

		int timeout = -1;
		int rep_ms = wl_next_repeat_ms(app.wl);
		if (rep_ms >= 0 && (timeout < 0 || rep_ms < timeout))
			timeout = rep_ms;

		int64_t tnow = now_ms();
		if (app.refine_at_ms > 0) {
			int d = (int)(app.refine_at_ms - tnow);
			if (d < 0) d = 0;
			if (timeout < 0 || d < timeout) timeout = d;
		}
		if (app.has_image && app.img.is_animated && app.img.playing && app.next_anim_ms > 0) {
			int d = (int)(app.next_anim_ms - tnow);
			if (d < 0) d = 0;
			if (timeout < 0 || d < timeout) timeout = d;
		}
		if (app.slideshow_duration > 0.0 && app.list.count > 1) {
			int64_t target = app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0);
			int d = (int)(target - tnow);
			if (d < 0) d = 0;
			if (timeout < 0 || d < timeout) timeout = d;
		}

		struct pollfd pfds[3];
		int nfds = 0;
		pfds[nfds++] = (struct pollfd){ .fd = wl_get_fd(app.wl), .events = POLLIN };
		int inot_idx = -1, ipc_idx = -1;
		if (app.inotify_fd >= 0) {
			inot_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = app.inotify_fd, .events = POLLIN };
		}
		if (app.ipc_fd >= 0) {
			ipc_idx = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = app.ipc_fd, .events = POLLIN };
		}

		int pr = poll(pfds, (nfds_t)nfds, timeout);
		if (pr < 0) {
			wl_finish_read(app.wl, false);
			if (errno != EINTR)
				break;
			continue;
		}

		bool wl_readable = (pr > 0 && (pfds[0].revents & POLLIN) != 0);
		if (!wl_finish_read(app.wl, wl_readable))
			break;
		if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP)))
			break;

		if (pr > 0) {
			if (inot_idx >= 0 && (pfds[inot_idx].revents & POLLIN))
				handle_inotify(&app);
			if (ipc_idx >= 0 && (pfds[ipc_idx].revents & POLLIN))
				handle_ipc(&app);
		}

		wl_process_repeat(app.wl);

		tnow = now_ms();
		if (app.refine_at_ms > 0 && tnow >= app.refine_at_ms) {
			app.refine_at_ms = 0;
			if (app.has_image && view_needs_fullres(&app.view, &app.img))
				image_upgrade_fullres(&app.img, list_current(&app.list));
			update_title(&app);
			app.dirty = true;
		}
		if (app.has_image && app.img.is_animated && app.img.playing &&
		    app.next_anim_ms > 0 && tnow >= app.next_anim_ms) {
			if (image_next_frame(&app.img))
				app.dirty = true;
			app.next_anim_ms = tnow + app.img.frame_delay_ms;
		}
		if (app.slideshow_duration > 0.0 && app.list.count > 1) {
			int64_t target = app.slideshow_start_ms + (int64_t)(app.slideshow_duration * 1000.0);
			if (tnow >= target) {
				if (list_move(&app.list, 1))
					load_current_image(&app, false);
				else
					app.slideshow_start_ms = tnow;
			}
		}
	}

	if (app.cfg.list_files_at_exit)
		list_print_all(&app.list);

	if (app.ipc_fd >= 0) {
		close(app.ipc_fd);
		if (app.ipc_path[0]) unlink(app.ipc_path);
	}
	if (app.inotify_fd >= 0)
		close(app.inotify_fd);
	image_free(&app.img);
	wl_destroy(app.wl);
	list_free(&app.list);
	config_free(&app.cfg);
	return 0;
}
