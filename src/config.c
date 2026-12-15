#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static bool parse_bool(const char *s, bool *out) {
	if (!s) return false;
	if (strcasecmp(s, "true") == 0 || strcmp(s, "1") == 0 || strcasecmp(s, "yes") == 0) {
		*out = true;
		return true;
	}
	if (strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0 || strcasecmp(s, "no") == 0) {
		*out = false;
		return true;
	}
	return false;
}

bool parse_hex_rgb(const char *s, uint32_t *out_rgb) {
	if (!s) return false;
	if (s[0] == '#') s++;
	if (strlen(s) != 6) return false;
	char *end = NULL;
	unsigned long v = strtoul(s, &end, 16);
	if (!end || *end != '\0') return false;
	*out_rgb = (uint32_t)(v & 0xFFFFFFu);
	return true;
}

bool parse_hex_byte(const char *s, uint8_t *out_byte) {
	if (!s || strlen(s) != 2) return false;
	char *end = NULL;
	unsigned long v = strtoul(s, &end, 16);
	if (!end || *end != '\0' || v > 0xFF) return false;
	*out_byte = (uint8_t)v;
	return true;
}

bool parse_scaling_mode(const char *s, enum kimv_scaling *out) {
	if (!s) return false;
	if (strcmp(s, "none") == 0)   { *out = KIMV_SCALE_NONE;   return true; }
	if (strcmp(s, "shrink") == 0) { *out = KIMV_SCALE_SHRINK; return true; }
	if (strcmp(s, "full") == 0)   { *out = KIMV_SCALE_FULL;   return true; }
	if (strcmp(s, "crop") == 0)   { *out = KIMV_SCALE_CROP;   return true; }
	return false;
}

bool parse_upscaling_mode(const char *s, enum kimv_upscaling *out) {
	if (!s) return false;
	if (strcmp(s, "linear") == 0)            { *out = KIMV_UPSCALE_LINEAR;  return true; }
	if (strcmp(s, "nearest_neighbour") == 0) { *out = KIMV_UPSCALE_NEAREST; return true; }
	return false;
}

void config_init(struct kimv_config *cfg) {
	memset(cfg, 0, sizeof(*cfg));
	cfg->width = 1280;
	cfg->height = 720;
	cfg->loop_input = true;
	cfg->drag_and_drop = true;
	cfg->browse_directory = false;
	cfg->scaling = KIMV_SCALE_FULL;
	cfg->upscaling = KIMV_UPSCALE_LINEAR;
	cfg->bg_checks = false;
	cfg->bg_rgb = 0x000000u;
	cfg->init_pan_x = 0.5;
	cfg->init_pan_y = 0.5;

	cfg->overlay.visible = false;
	cfg->overlay.position_bottom = false;
	cfg->overlay.text_rgb = 0xFFFFFFu;
	cfg->overlay.text_alpha = 0xFF;
	cfg->overlay.bg_rgb = 0x000000u;
	cfg->overlay.bg_alpha = 0xC3;
	cfg->overlay.font_scale = 1;

	snprintf(cfg->title_text, sizeof(cfg->title_text),
	         "kimv - [${imv_current_index}/${imv_file_count}] [${imv_width}x${imv_height}] ${imv_current_file} [${imv_scale}%%]");
	snprintf(cfg->overlay_text, sizeof(cfg->overlay_text),
	         "[${imv_current_index}/${imv_file_count}] ${imv_width}x${imv_height} [${imv_scale}%%] ${imv_current_file}");
	snprintf(cfg->app_id, sizeof(cfg->app_id), "kimv");

	/* Standard imv command aliases */
	config_set_alias(cfg, "q",  "quit");
	config_set_alias(cfg, "n",  "next");
	config_set_alias(cfg, "p",  "prev");
	config_set_alias(cfg, "g",  "goto");
	config_set_alias(cfg, "z",  "zoom");
	config_set_alias(cfg, "o",  "open");
	config_set_alias(cfg, "ss", "slideshow");
	config_set_alias(cfg, "bg", "background");
}

void config_free(struct kimv_config *cfg) {
	for (size_t i = 0; i < cfg->bind_count; i++) {
		free(cfg->binds[i].keys);
		free(cfg->binds[i].cmd);
	}
	free(cfg->binds);
	for (size_t i = 0; i < cfg->alias_count; i++) {
		free(cfg->aliases[i].name);
		free(cfg->aliases[i].target);
	}
	free(cfg->aliases);
	memset(cfg, 0, sizeof(*cfg));
}

void config_set_bind(struct kimv_config *cfg, const char *keys, const char *cmd) {
	if (!keys || !keys[0] || !cmd)
		return;
	for (size_t i = 0; i < cfg->bind_count; i++) {
		if (strcmp(cfg->binds[i].keys, keys) == 0) {
			char *ncmd = strdup(cmd);
			if (!ncmd) return;
			free(cfg->binds[i].cmd);
			cfg->binds[i].cmd = ncmd;
			return;
		}
	}
	if (cfg->bind_count == cfg->bind_cap) {
		size_t ncap = cfg->bind_cap ? cfg->bind_cap * 2 : 32;
		struct kimv_bind *nb = realloc(cfg->binds, ncap * sizeof(*nb));
		if (!nb) return;
		cfg->binds = nb;
		cfg->bind_cap = ncap;
	}
	char *k = strdup(keys);
	char *c = strdup(cmd);
	if (!k || !c) {
		free(k);
		free(c);
		return;
	}
	cfg->binds[cfg->bind_count].keys = k;
	cfg->binds[cfg->bind_count].cmd = c;
	cfg->bind_count++;
}

void config_set_alias(struct kimv_config *cfg, const char *name, const char *target) {
	if (!name || !name[0] || !target)
		return;
	for (size_t i = 0; i < cfg->alias_count; i++) {
		if (strcmp(cfg->aliases[i].name, name) == 0) {
			char *nt = strdup(target);
			if (!nt) return;
			free(cfg->aliases[i].target);
			cfg->aliases[i].target = nt;
			return;
		}
	}
	if (cfg->alias_count == cfg->alias_cap) {
		size_t ncap = cfg->alias_cap ? cfg->alias_cap * 2 : 16;
		struct kimv_alias *na = realloc(cfg->aliases, ncap * sizeof(*na));
		if (!na) return;
		cfg->aliases = na;
		cfg->alias_cap = ncap;
	}
	char *n = strdup(name);
	char *t = strdup(target);
	if (!n || !t) {
		free(n);
		free(t);
		return;
	}
	cfg->aliases[cfg->alias_count].name = n;
	cfg->aliases[cfg->alias_count].target = t;
	cfg->alias_count++;
}

const char *config_resolve_alias(const struct kimv_config *cfg, const char *name) {
	for (size_t i = 0; i < cfg->alias_count; i++) {
		if (strcmp(cfg->aliases[i].name, name) == 0)
			return cfg->aliases[i].target;
	}
	return NULL;
}

void config_add_default_binds(struct kimv_config *cfg) {
	static const char *const defaults[][2] = {
		{ "q",               "quit" },
		{ "<Left>",          "prev" },
		{ "<bracketleft>",   "prev" },
		{ "<Right>",         "next" },
		{ "<bracketright>",  "next" },
		{ "gg",              "goto 1" },
		{ "<Shift+G>",       "goto -1" },
		{ "j",               "pan 0 -50" },
		{ "k",               "pan 0 50" },
		{ "h",               "pan 50 0" },
		{ "l",               "pan -50 0" },
		{ "<Up>",            "zoom 1" },
		{ "<Shift+plus>",    "zoom 1" },
		{ "<plus>",          "zoom 1" },
		{ "<equal>",         "zoom 1" },
		{ "i",               "zoom 1" },
		{ "<Down>",          "zoom -1" },
		{ "<minus>",         "zoom -1" },
		{ "o",               "zoom -1" },
		{ "<Ctrl+r>",        "rotate by 90" },
		{ "x",               "close" },
		{ "f",               "fullscreen" },
		{ "d",               "overlay" },
		{ "p",               "exec echo \"$imv_current_file\"" },
		{ "c",               "center" },
		{ "s",               "scaling next" },
		{ "<Shift+S>",       "upscaling next" },
		{ "a",               "zoom actual" },
		{ "r",               "reset" },
		{ "<period>",        "next_frame" },
		{ "<space>",         "toggle_playing" },
		{ "t",               "slideshow +1" },
		{ "<Shift+T>",       "slideshow -1" },
	};
	for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
		config_set_bind(cfg, defaults[i][0], defaults[i][1]);
}

static int ini_cb(void *user, const char *section, const char *name, const char *value) {
	struct kimv_config *cfg = (struct kimv_config *)user;
	if (!section || !name || !value)
		return 1;

	if (strcmp(section, "options") == 0) {
		if (strcmp(name, "background") == 0) {
			if (strcmp(value, "checks") == 0) {
				cfg->bg_checks = true;
			} else if (parse_hex_rgb(value, &cfg->bg_rgb)) {
				cfg->bg_checks = false;
			}
		} else if (strcmp(name, "fullscreen") == 0) {
			parse_bool(value, &cfg->fullscreen);
		} else if (strcmp(name, "width") == 0) {
			int w = atoi(value);
			if (w > 0) cfg->width = w;
		} else if (strcmp(name, "height") == 0) {
			int h = atoi(value);
			if (h > 0) cfg->height = h;
		} else if (strcmp(name, "initial_pan") == 0) {
			double px = 50.0, py = 50.0;
			if (sscanf(value, "[ %lf , %lf ]", &px, &py) == 2 ||
			    sscanf(value, "%lf %lf", &px, &py) == 2) {
				cfg->init_pan_x = px / 100.0;
				cfg->init_pan_y = py / 100.0;
			}
		} else if (strcmp(name, "list_files_at_exit") == 0) {
			parse_bool(value, &cfg->list_files_at_exit);
		} else if (strcmp(name, "loop_input") == 0) {
			parse_bool(value, &cfg->loop_input);
		} else if (strcmp(name, "overlay") == 0) {
			parse_bool(value, &cfg->overlay.visible);
		} else if (strcmp(name, "overlay_text") == 0) {
			snprintf(cfg->overlay_text, sizeof(cfg->overlay_text), "%.255s", value);
		} else if (strcmp(name, "overlay_text_color") == 0) {
			parse_hex_rgb(value, &cfg->overlay.text_rgb);
		} else if (strcmp(name, "overlay_text_alpha") == 0) {
			parse_hex_byte(value, &cfg->overlay.text_alpha);
		} else if (strcmp(name, "overlay_background_color") == 0) {
			parse_hex_rgb(value, &cfg->overlay.bg_rgb);
		} else if (strcmp(name, "overlay_background_alpha") == 0) {
			parse_hex_byte(value, &cfg->overlay.bg_alpha);
		} else if (strcmp(name, "overlay_position_bottom") == 0) {
			parse_bool(value, &cfg->overlay.position_bottom);
		} else if (strcmp(name, "overlay_font") == 0) {
			/* Parse optional ":size" to pick 1x or 2x bitmap font scale cleanly. */
			const char *colon = strchr(value, ':');
			if (colon) {
				int sz = atoi(colon + 1);
				cfg->overlay.font_scale = (sz >= 26) ? 2 : 1;
			}
		} else if (strcmp(name, "recursively") == 0) {
			parse_bool(value, &cfg->recursive);
		} else if (strcmp(name, "scaling_mode") == 0) {
			parse_scaling_mode(value, &cfg->scaling);
		} else if (strcmp(name, "upscaling_method") == 0) {
			parse_upscaling_mode(value, &cfg->upscaling);
		} else if (strcmp(name, "slideshow_duration") == 0) {
			double d = atof(value);
			if (d >= 0.0) cfg->slideshow_duration = d;
		} else if (strcmp(name, "suppress_default_binds") == 0) {
			parse_bool(value, &cfg->suppress_default_binds);
		} else if (strcmp(name, "drag_and_drop") == 0) {
			parse_bool(value, &cfg->drag_and_drop);
		} else if (strcmp(name, "browse_directory") == 0) {
			parse_bool(value, &cfg->browse_directory);
		} else if (strcmp(name, "title_text") == 0) {
			snprintf(cfg->title_text, sizeof(cfg->title_text), "%.255s", value);
		}
	} else if (strcmp(section, "aliases") == 0) {
		config_set_alias(cfg, name, value);
	} else if (strcmp(section, "binds") == 0) {
		config_set_bind(cfg, name, value);
	}
	return 1;
}

/* Strip trailing # comment outside quotes and trim whitespace. */
static void toml_strip_comment_and_trim(char *s) {
	char q = 0;
	for (size_t i = 0; s[i]; i++) {
		if (q == '"' && s[i] == '\\' && s[i + 1]) {
			i++;
			continue;
		}
		if (q == 0 && (s[i] == '"' || s[i] == '\'')) {
			q = s[i];
		} else if (q != 0 && s[i] == q) {
			q = 0;
		} else if (q == 0 && s[i] == '#') {
			s[i] = '\0';
			break;
		}
	}
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1]))
		s[--n] = '\0';
}

/* Parse a TOML key or string token (quoted "..."/'...' or bare). */
static const char *toml_parse_token(const char *p, char stop_ch, char *out, size_t out_sz) {
	while (*p && isspace((unsigned char)*p)) p++;
	size_t oi = 0;
	if (*p == '"' || *p == '\'') {
		char q = *p++;
		while (*p && *p != q) {
			char c = *p++;
			if (q == '"' && c == '\\' && *p) {
				char esc = *p++;
				if (esc == 'n') c = '\n';
				else if (esc == 't') c = '\t';
				else c = esc;
			}
			if (oi + 1 < out_sz) out[oi++] = c;
		}
		if (*p == q) p++;
		out[oi] = '\0';
		while (*p && isspace((unsigned char)*p)) p++;
		return p;
	}
	while (*p && *p != stop_ch) {
		if (oi + 1 < out_sz) out[oi++] = *p;
		p++;
	}
	while (oi > 0 && isspace((unsigned char)out[oi - 1]))
		oi--;
	out[oi] = '\0';
	return p;
}

/* shortcut: supports flat [table] headers, strings, bools, numbers, and single-line arrays;
 * add nested dotted tables or multiline strings only if future options need them. */
static bool parse_toml_lines(struct kimv_config *cfg, const char *text) {
	char section[64] = "";
	const char *p = text;
	char line[1024];

	while (*p) {
		size_t len = 0;
		while (p[len] && p[len] != '\n' && p[len] != '\r')
			len++;
		size_t copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
		memcpy(line, p, copy);
		line[copy] = '\0';
		p += len;
		while (*p == '\n' || *p == '\r') p++;

		toml_strip_comment_and_trim(line);
		char *s = line;
		while (*s && isspace((unsigned char)*s)) s++;
		if (*s == '\0')
			continue;

		if (*s == '[') {
			char *end = strchr(s + 1, ']');
			if (!end)
				continue;
			*end = '\0';
			char *t = s + 1;
			while (*t && isspace((unsigned char)*t)) t++;
			size_t tl = strlen(t);
			while (tl > 0 && isspace((unsigned char)t[tl - 1])) t[--tl] = '\0';
			snprintf(section, sizeof(section), "%s", t);
			continue;
		}

		char key[128], val[512];
		const char *after_key = toml_parse_token(s, '=', key, sizeof(key));
		if (*after_key != '=' || key[0] == '\0')
			continue;
		toml_parse_token(after_key + 1, '\0', val, sizeof(val));
		ini_cb(cfg, section, key, val);
	}
	return true;
}

bool config_load_file(struct kimv_config *cfg, const char *path) {
	if (!path || access(path, R_OK) != 0)
		return false;
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz < 0 || sz > 1024 * 1024) {
		fclose(f);
		return false;
	}
	rewind(f);
	char *buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return false;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	buf[n] = '\0';
	bool ok = parse_toml_lines(cfg, buf);
	free(buf);
	return ok;
}

bool config_load_string(struct kimv_config *cfg, const char *toml_str) {
	if (!toml_str)
		return false;
	return parse_toml_lines(cfg, toml_str);
}

static void mkdir_p(const char *dir) {
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s", dir);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	mkdir(tmp, 0755);
}

static void ensure_user_config(const char *dst_dir, const char *dst_file) {
	if (access(dst_file, F_OK) == 0)
		return;
	mkdir_p(dst_dir);
	FILE *out = fopen(dst_file, "wx");
	if (!out)
		return;
	FILE *src = fopen("/etc/kimv/config.toml", "r");
	if (src) {
		char buf[1024];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), src)) > 0)
			fwrite(buf, 1, n, out);
		fclose(src);
	} else {
		fputs(
			"# Default configuration for kimv (TOML)\n\n"
			"[options]\n"
			"# Enable Wayland drag-and-drop of image files/folders onto the kimv window\n"
			"drag_and_drop = true\n\n"
			"# Load sibling images in the same folder when opening a single photo (Left/Right next/prev)\n"
			"browse_directory = false\n\n"
			"# background = \"000000\"       # 6-digit hex or \"checks\"\n"
			"# scaling_mode = \"full\"       # \"none\", \"shrink\", \"full\", \"crop\"\n"
			"# upscaling_method = \"linear\" # \"linear\" or \"nearest_neighbour\"\n"
			"# overlay = false\n",
			out);
	}
	fclose(out);
}

void config_load_default_files(struct kimv_config *cfg) {
	const char *env = getenv("kimv_config");
	if (env && config_load_file(cfg, env))
		goto apply_defaults;

	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	char dir[512], path[576];

	if (xdg && xdg[0]) {
		snprintf(dir, sizeof(dir), "%s/kimv", xdg);
		snprintf(path, sizeof(path), "%s/config.toml", dir);
		ensure_user_config(dir, path);
		if (config_load_file(cfg, path)) goto apply_defaults;
	} else if (home && home[0]) {
		snprintf(dir, sizeof(dir), "%s/.config/kimv", home);
		snprintf(path, sizeof(path), "%s/config.toml", dir);
		ensure_user_config(dir, path);
		if (config_load_file(cfg, path)) goto apply_defaults;
	}
	config_load_file(cfg, "/etc/kimv/config.toml");

apply_defaults:
	if (!cfg->suppress_default_binds) {
		/* Preserve user overrides by applying defaults only if not already bound. */
		struct kimv_config tmp;
		config_init(&tmp);
		config_add_default_binds(&tmp);
		for (size_t i = 0; i < tmp.bind_count; i++) {
			bool exists = false;
			for (size_t j = 0; j < cfg->bind_count; j++) {
				if (strcmp(cfg->binds[j].keys, tmp.binds[i].keys) == 0) {
					exists = true;
					break;
				}
			}
			if (!exists)
				config_set_bind(cfg, tmp.binds[i].keys, tmp.binds[i].cmd);
		}
		config_free(&tmp);
	}
}

bool config_format_key(xkb_keysym_t sym, bool ctrl, bool alt, bool shift,
                       char *out, size_t out_sz) {
	if (sym == XKB_KEY_NoSymbol ||
	    sym == XKB_KEY_Shift_L || sym == XKB_KEY_Shift_R ||
	    sym == XKB_KEY_Control_L || sym == XKB_KEY_Control_R ||
	    sym == XKB_KEY_Alt_L || sym == XKB_KEY_Alt_R ||
	    sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R ||
	    sym == XKB_KEY_Caps_Lock) {
		return false;
	}

	char name[64];
	if (xkb_keysym_get_name(sym, name, sizeof(name)) <= 0)
		return false;

	bool has_mod = ctrl || alt || shift;
	bool single_char = (strlen(name) == 1);

	if (!has_mod && single_char) {
		snprintf(out, out_sz, "%s", name);
		return true;
	}

	/* Match imv(5) modifier order: Ctrl+Meta+Shift+<keyname>. */
	size_t pos = 0;
	pos += (size_t)snprintf(out + pos, out_sz - pos, "<");
	if (ctrl && pos < out_sz)  pos += (size_t)snprintf(out + pos, out_sz - pos, "Ctrl+");
	if (alt && pos < out_sz)   pos += (size_t)snprintf(out + pos, out_sz - pos, "Meta+");
	if (shift && pos < out_sz) pos += (size_t)snprintf(out + pos, out_sz - pos, "Shift+");
	if (pos < out_sz)          snprintf(out + pos, out_sz - pos, "%s>", name);
	return true;
}

enum key_match_result config_match_key(const struct kimv_config *cfg,
                                       const char *seq, const char **out_cmd) {
	size_t slen = strlen(seq);
	if (slen == 0)
		return KEY_MATCH_NONE;

	bool has_prefix = false;
	for (size_t i = 0; i < cfg->bind_count; i++) {
		const char *k = cfg->binds[i].keys;
		if (strcmp(k, seq) == 0) {
			if (out_cmd) *out_cmd = cfg->binds[i].cmd;
			return KEY_MATCH_EXACT;
		}
		if (strncmp(k, seq, slen) == 0)
			has_prefix = true;
	}
	return has_prefix ? KEY_MATCH_PREFIX : KEY_MATCH_NONE;
}

void config_split_commands(const char *cmd_line,
                           void (*cb)(const char *cmd, void *ud), void *ud) {
	if (!cmd_line || !cb)
		return;
	size_t len = strlen(cmd_line);
	char *buf = malloc(len + 1);
	if (!buf)
		return;

	size_t out_len = 0;
	char quote = 0;
	for (size_t i = 0; i <= len; i++) {
		char c = cmd_line[i];
		if (c == '\\' && quote != '\'' && i + 1 < len) {
			buf[out_len++] = cmd_line[++i];
			continue;
		}
		if ((c == '\'' || c == '"') && (quote == 0 || quote == c)) {
			quote = (quote == 0) ? c : 0;
			buf[out_len++] = c;
			continue;
		}
		if ((c == ';' && quote == 0) || c == '\0') {
			buf[out_len] = '\0';
			char *s = buf;
			while (*s && isspace((unsigned char)*s)) s++;
			size_t sl = strlen(s);
			while (sl > 0 && isspace((unsigned char)s[sl - 1])) s[--sl] = '\0';
			if (sl > 0)
				cb(s, ud);
			out_len = 0;
			continue;
		}
		buf[out_len++] = c;
	}
	free(buf);
}

static bool lookup_var(const char *name, const struct kimv_vars *v,
                       char *val, size_t val_sz) {
	if (strncmp(name, "imv_", 4) == 0)
		name += 4;
	else if (strncmp(name, "kimv_", 5) == 0)
		name += 5;
	else {
		const char *e = getenv(name);
		if (!e) return false;
		snprintf(val, val_sz, "%s", e);
		return true;
	}

	if (strcmp(name, "pid") == 0)
		snprintf(val, val_sz, "%d", v->pid);
	else if (strcmp(name, "current_file") == 0)
		snprintf(val, val_sz, "%s", v->current_file ? v->current_file : "");
	else if (strcmp(name, "scaling_mode") == 0)
		snprintf(val, val_sz, "%s", v->scaling_mode ? v->scaling_mode : "full");
	else if (strcmp(name, "loading") == 0)
		snprintf(val, val_sz, "%d", v->loading ? 1 : 0);
	else if (strcmp(name, "current_index") == 0)
		snprintf(val, val_sz, "%zu", v->current_index);
	else if (strcmp(name, "file_count") == 0)
		snprintf(val, val_sz, "%zu", v->file_count);
	else if (strcmp(name, "width") == 0)
		snprintf(val, val_sz, "%d", v->width);
	else if (strcmp(name, "height") == 0)
		snprintf(val, val_sz, "%d", v->height);
	else if (strcmp(name, "scale") == 0)
		snprintf(val, val_sz, "%d", v->scale_pct);
	else if (strcmp(name, "slideshow_duration") == 0)
		snprintf(val, val_sz, "%.1f", v->slideshow_duration);
	else if (strcmp(name, "slideshow_elapsed") == 0)
		snprintf(val, val_sz, "%.1f", v->slideshow_elapsed);
	else
		return false;
	return true;
}

/* shortcut: expands $var/${var} in-process without running $(cmd) subshells,
 * keeping overlay/title redraws fork-free; add popen() if shell expansion is needed. */
void config_expand_vars(const char *tmpl, const struct kimv_vars *vars,
                        char *out, size_t out_sz) {
	if (!out || out_sz == 0)
		return;
	if (!tmpl || !vars) {
		out[0] = '\0';
		return;
	}

	size_t oi = 0;
	for (size_t i = 0; tmpl[i] && oi + 1 < out_sz; ) {
		if (tmpl[i] == '$' && (tmpl[i + 1] == '{' || isalpha((unsigned char)tmpl[i + 1]) || tmpl[i + 1] == '_')) {
			char vname[64];
			size_t vi = 0;
			size_t j = i + 1;
			bool braced = (tmpl[j] == '{');
			if (braced) j++;
			while (tmpl[j] && (isalnum((unsigned char)tmpl[j]) || tmpl[j] == '_')) {
				if (vi + 1 < sizeof(vname))
					vname[vi++] = tmpl[j];
				j++;
			}
			vname[vi] = '\0';
			if (!braced || tmpl[j] == '}') {
				if (braced) j++;
				char val[512];
				if (lookup_var(vname, vars, val, sizeof(val))) {
					for (size_t k = 0; val[k] && oi + 1 < out_sz; k++)
						out[oi++] = val[k];
				}
				i = j;
				continue;
			}
		}
		out[oi++] = tmpl[i++];
	}
	out[oi] = '\0';
}

static void set_dual_env(const char *suffix, const char *val) {
	char k1[64], k2[64];
	snprintf(k1, sizeof(k1), "imv_%s", suffix);
	snprintf(k2, sizeof(k2), "kimv_%s", suffix);
	setenv(k1, val, 1);
	setenv(k2, val, 1);
}

void config_export_env(const struct kimv_vars *v) {
	char buf[64];
	snprintf(buf, sizeof(buf), "%d", v->pid); set_dual_env("pid", buf);
	set_dual_env("current_file", v->current_file ? v->current_file : "");
	set_dual_env("scaling_mode", v->scaling_mode ? v->scaling_mode : "full");
	set_dual_env("loading", v->loading ? "1" : "0");
	snprintf(buf, sizeof(buf), "%zu", v->current_index); set_dual_env("current_index", buf);
	snprintf(buf, sizeof(buf), "%zu", v->file_count); set_dual_env("file_count", buf);
	snprintf(buf, sizeof(buf), "%d", v->width); set_dual_env("width", buf);
	snprintf(buf, sizeof(buf), "%d", v->height); set_dual_env("height", buf);
	snprintf(buf, sizeof(buf), "%d", v->scale_pct); set_dual_env("scale", buf);
	snprintf(buf, sizeof(buf), "%.1f", v->slideshow_duration); set_dual_env("slideshow_duration", buf);
	snprintf(buf, sizeof(buf), "%.1f", v->slideshow_elapsed); set_dual_env("slideshow_elapsed", buf);
}
