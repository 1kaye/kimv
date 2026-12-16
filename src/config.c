#include "config.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
static double clampd(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

static char *trim_ws(char *s) {
	while (*s && isspace((unsigned char)*s)) s++;
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
	return s;
}

static bool parse_bool(const char *s, bool *out) {
	if (!s) return false;
	if (!strcasecmp(s, "true") || !strcmp(s, "1") || !strcasecmp(s, "yes")) return (*out = true);
	if (!strcasecmp(s, "false") || !strcmp(s, "0") || !strcasecmp(s, "no")) return (*out = false, true);
	return false;
}

static bool parse_hex_n(const char *s, size_t n, uint32_t *out) {
	if (!s) return false;
	uint32_t v = 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!isxdigit(c)) return false;
		v = (v << 4) | (c <= '9' ? (uint32_t)(c - '0') : (uint32_t)((c | 32u) - 'a' + 10));
	}
	return s[n] == '\0' ? (*out = v, true) : false;
}

bool parse_hex_rgb(const char *s, uint32_t *out_rgb) {
	return s ? parse_hex_n(s[0] == '#' ? s + 1 : s, 6, out_rgb) : false;
}

bool parse_hex_byte(const char *s, uint8_t *out_byte) {
	uint32_t v = 0;
	return parse_hex_n(s, 2, &v) ? (*out_byte = (uint8_t)v, true) : false;
}

bool parse_bg(const char *s, bool *out_checks, uint32_t *out_rgb) {
	if (!s) return false;
	if (strcmp(s, "checks") == 0) return (*out_checks = true);
	return parse_hex_rgb(s, out_rgb) ? (*out_checks = false, true) : false;
}

static bool parse_enum(const char *s, const char *const *names, size_t n, int *out) {
	for (size_t i = 0; s && i < n; i++)
		if (strcmp(s, names[i]) == 0) return (*out = (int)i, true);
	return false;
}

bool parse_scaling_mode(const char *s, enum kimv_scaling *out) {
	static const char *const names[] = { "none", "shrink", "full", "crop" };
	int v = 0;
	return parse_enum(s, names, ARRAY_LEN(names), &v) ? (*out = (enum kimv_scaling)v, true) : false;
}

bool parse_upscaling_mode(const char *s, enum kimv_upscaling *out) {
	static const char *const names[] = { "linear", "nearest_neighbour" };
	int v = 0;
	return parse_enum(s, names, ARRAY_LEN(names), &v) ? (*out = (enum kimv_upscaling)v, true) : false;
}

static void kv_free(struct kimv_kv_list *l) {
	for (size_t i = 0; i < l->count; i++) { free(l->items[i].key); free(l->items[i].val); }
	free(l->items);
	*l = (struct kimv_kv_list){0};
}

static void kv_set(struct kimv_kv_list *l, const char *k, const char *v, bool overwrite) {
	if (!k || !k[0] || !v) return;
	for (size_t i = 0; i < l->count; i++) {
		if (strcmp(l->items[i].key, k) != 0) continue;
		if (overwrite) {
			char *nv = strdup(v);
			if (nv) { free(l->items[i].val); l->items[i].val = nv; }
		}
		return;
	}
	if (l->count == l->cap) {
		size_t ncap = l->cap ? l->cap * 2 : 32;
		struct kimv_kv *ni = realloc(l->items, ncap * sizeof(*ni));
		if (!ni) return;
		l->items = ni; l->cap = ncap;
	}
	char *nk = strdup(k), *nv = strdup(v);
	if (!nk || !nv) { free(nk); free(nv); return; }
	l->items[l->count++] = (struct kimv_kv){ nk, nv };
}

void config_set_bind(struct kimv_config *cfg, const char *k, const char *c) { kv_set(&cfg->binds, k, c, true); }
void config_set_alias(struct kimv_config *cfg, const char *n, const char *t) { kv_set(&cfg->aliases, n, t, true); }

const char *config_resolve_alias(const struct kimv_config *cfg, const char *name) {
	for (size_t i = 0; name && i < cfg->aliases.count; i++)
		if (strcmp(cfg->aliases.items[i].key, name) == 0) return cfg->aliases.items[i].val;
	return NULL;
}

void config_init(struct kimv_config *cfg) {
	static const char *const aliases[][2] = {
		{ "q", "quit" }, { "n", "next" }, { "p", "prev" }, { "g", "goto" },
		{ "z", "zoom" }, { "o", "open" }, { "ss", "slideshow" }, { "bg", "background" },
	};
	*cfg = (struct kimv_config){
		.width = 1280, .height = 720, .loop_input = true,
		.drag_and_drop = true, .file_dialog = true,
		.scaling = KIMV_SCALE_FULL, .upscaling = KIMV_UPSCALE_LINEAR,
		.init_pan_x = 0.5, .init_pan_y = 0.5,
		.overlay = { .text_rgb = 0xFFFFFFu, .text_alpha = 0xFF, .bg_alpha = 0xC3, .font_scale = 1 },
		.title_text = "kimv - [${imv_current_index}/${imv_file_count}] [${imv_width}x${imv_height}] ${imv_current_file} [${imv_scale}%]",
		.overlay_text = "[${imv_current_index}/${imv_file_count}] ${imv_width}x${imv_height} [${imv_scale}%] ${imv_current_file}",
		.app_id = "kimv",
	};
	for (size_t i = 0; i < ARRAY_LEN(aliases); i++)
		kv_set(&cfg->aliases, aliases[i][0], aliases[i][1], true);
}

void config_free(struct kimv_config *cfg) {
	kv_free(&cfg->binds); kv_free(&cfg->aliases); memset(cfg, 0, sizeof(*cfg));
}

static void add_default_binds(struct kimv_config *cfg, bool overwrite) {
	static const char *const defaults[][2] = {
		{ "q", "quit" }, { "<Left>", "prev" }, { "<bracketleft>", "prev" },
		{ "<Right>", "next" }, { "<bracketright>", "next" },
		{ "gg", "goto 1" }, { "<Shift+G>", "goto -1" },
		{ "j", "pan 0 -50" }, { "k", "pan 0 50" }, { "h", "pan 50 0" }, { "l", "pan -50 0" },
		{ "<Up>", "zoom 1" }, { "<Shift+plus>", "zoom 1" }, { "<plus>", "zoom 1" },
		{ "<equal>", "zoom 1" }, { "i", "zoom 1" },
		{ "<Down>", "zoom -1" }, { "<minus>", "zoom -1" }, { "o", "zoom -1" },
		{ "<Ctrl+r>", "rotate by 90" }, { "x", "close" }, { "f", "fullscreen" },
		{ "d", "overlay" }, { "p", "exec echo \"$imv_current_file\"" },
		{ "c", "center" }, { "s", "scaling next" }, { "<Shift+S>", "upscaling next" },
		{ "a", "zoom actual" }, { "r", "reset" }, { "<period>", "next_frame" },
		{ "<space>", "toggle_playing" }, { "t", "slideshow +1" }, { "<Shift+T>", "slideshow -1" },
	};
	for (size_t i = 0; i < ARRAY_LEN(defaults); i++)
		kv_set(&cfg->binds, defaults[i][0], defaults[i][1], overwrite);
	if (cfg->file_dialog && !cfg->suppress_default_binds)
		kv_set(&cfg->binds, "<Ctrl+o>", "open_dialog", overwrite);
}

void config_add_default_binds(struct kimv_config *cfg) { add_default_binds(cfg, true); }

enum opt_kind { OPT_BOOL, OPT_DIM, OPT_RGB, OPT_BYTE, OPT_STR256, OPT_SCALE, OPT_UPSCALE, OPT_DUR, OPT_BG, OPT_PAN, OPT_FONT };
#define OPT(n, k, f) { n, OPT_##k, offsetof(struct kimv_config, f) }
static const struct { const char *name; enum opt_kind kind; size_t off; } opt_table[] = {
	OPT("fullscreen", BOOL, fullscreen), OPT("list_files_at_exit", BOOL, list_files_at_exit),
	OPT("loop_input", BOOL, loop_input), OPT("recursively", BOOL, recursive),
	OPT("suppress_default_binds", BOOL, suppress_default_binds), OPT("drag_and_drop", BOOL, drag_and_drop),
	OPT("file_dialog", BOOL, file_dialog), OPT("browse_directory", BOOL, browse_directory),
	OPT("overlay", BOOL, overlay.visible), OPT("overlay_position_bottom", BOOL, overlay.position_bottom),
	OPT("width", DIM, width), OPT("height", DIM, height),
	OPT("overlay_text_color", RGB, overlay.text_rgb), OPT("overlay_background_color", RGB, overlay.bg_rgb),
	OPT("overlay_text_alpha", BYTE, overlay.text_alpha), OPT("overlay_background_alpha", BYTE, overlay.bg_alpha),
	OPT("overlay_text", STR256, overlay_text), OPT("title_text", STR256, title_text),
	OPT("scaling_mode", SCALE, scaling), OPT("upscaling_method", UPSCALE, upscaling),
	OPT("slideshow_duration", DUR, slideshow_duration),
	OPT("background", BG, bg_rgb), OPT("initial_pan", PAN, init_pan_x), OPT("overlay_font", FONT, overlay.font_scale),
};
#undef OPT

static void apply_option(struct kimv_config *cfg, const char *name, const char *value) {
	for (size_t i = 0; i < ARRAY_LEN(opt_table); i++) {
		if (strcmp(name, opt_table[i].name) != 0) continue;
		void *dst = (char *)cfg + opt_table[i].off;
		char *end = NULL;
		switch (opt_table[i].kind) {
		case OPT_BOOL:    parse_bool(value, dst); break;
		case OPT_DIM: {
			long v = strtol(value, &end, 10);
			if (end && end != value && v > 0) *(int *)dst = v > 16384 ? 16384 : (int)v;
			break;
		}
		case OPT_RGB:     parse_hex_rgb(value, dst); break;
		case OPT_BYTE:    parse_hex_byte(value, dst); break;
		case OPT_STR256:  snprintf(dst, 256, "%.255s", value); break;
		case OPT_SCALE:   parse_scaling_mode(value, dst); break;
		case OPT_UPSCALE: parse_upscaling_mode(value, dst); break;
		case OPT_DUR: {
			double d = strtod(value, &end);
			if (end && end != value && isfinite(d) && d >= 0.0) *(double *)dst = clampd(d, 0.0, 86400.0);
			break;
		}
		case OPT_BG:      parse_bg(value, &cfg->bg_checks, &cfg->bg_rgb); break;
		case OPT_PAN: {
			double px = 50.0, py = 50.0;
			if ((sscanf(value, "[ %lf , %lf ]", &px, &py) == 2 || sscanf(value, "%lf %lf", &px, &py) == 2) &&
			    isfinite(px) && isfinite(py)) {
				cfg->init_pan_x = clampd(px / 100.0, 0.0, 1.0);
				cfg->init_pan_y = clampd(py / 100.0, 0.0, 1.0);
			}
			break;
		}
		case OPT_FONT: {
			const char *c = strchr(value, ':');
			if (c) cfg->overlay.font_scale = (atoi(c + 1) >= 26) ? 2 : 1;
			break;
		}
		}
		return;
	}
}

static const char *toml_parse_token(const char *p, char stop, char *out, size_t out_sz) {
	while (*p && isspace((unsigned char)*p)) p++;
	size_t oi = 0;
	if (*p == '"' || *p == '\'') {
		char q = *p++;
		while (*p && *p != q) {
			char c = *p++;
			if (q == '"' && c == '\\' && *p) {
				char e = *p++;
				c = (e == 'n') ? '\n' : (e == 't') ? '\t' : (e == 'r') ? '\r' : e;
			}
			if (oi + 1 < out_sz) out[oi++] = c;
		}
		if (*p == q) p++;
		out[oi] = '\0';
		while (*p && isspace((unsigned char)*p)) p++;
		return p;
	}
	while (*p && *p != stop) { if (oi + 1 < out_sz) out[oi++] = *p; p++; }
	while (oi > 0 && isspace((unsigned char)out[oi - 1])) oi--;
	out[oi] = '\0';
	return p;
}

static bool parse_toml_lines(struct kimv_config *cfg, const char *text) {
	char section[64] = "", line[1024];
	for (const char *p = text; *p; ) {
		size_t len = strcspn(p, "\r\n"), copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
		memcpy(line, p, copy); line[copy] = '\0';
		p += len;
		while (*p == '\n' || *p == '\r') p++;
		char q = 0;
		for (size_t i = 0; line[i]; i++) {
			if (q == '"' && line[i] == '\\' && line[i + 1]) i++;
			else if (!q && (line[i] == '"' || line[i] == '\'')) q = line[i];
			else if (q && line[i] == q) q = 0;
			else if (!q && line[i] == '#') { line[i] = '\0'; break; }
		}
		char *s = trim_ws(line);
		if (!*s) continue;
		if (*s == '[') {
			char *end = strchr(s + 1, ']');
			if (end) { *end = '\0'; snprintf(section, sizeof(section), "%s", trim_ws(s + 1)); }
			continue;
		}
		char key[128], val[512];
		const char *after = toml_parse_token(s, '=', key, sizeof(key));
		if (*after != '=' || !key[0]) continue;
		toml_parse_token(after + 1, '\0', val, sizeof(val));
		if (strcmp(section, "options") == 0) apply_option(cfg, key, val);
		else if (strcmp(section, "aliases") == 0) config_set_alias(cfg, key, val);
		else if (strcmp(section, "binds") == 0) config_set_bind(cfg, key, val);
	}
	return true;
}

bool config_load_file(struct kimv_config *cfg, const char *path) {
	FILE *f = (path && path[0]) ? fopen(path, "rb") : NULL;
	if (!f) return false;
	enum { MAX_CFG = 1024 * 1024 };
	size_t cap = 4096, len = 0;
	char *buf = malloc(cap);
	if (!buf) { fclose(f); return false; }
	for (;;) {
		if (len + 1 >= cap) {
			if (len > MAX_CFG) break;
			cap = cap * 2 < MAX_CFG + 2 ? cap * 2 : MAX_CFG + 2;
			char *nb = realloc(buf, cap);
			if (!nb) { free(buf); fclose(f); return false; }
			buf = nb;
		}
		size_t n = fread(buf + len, 1, cap - len - 1, f);
		len += n;
		if (n == 0) break;
	}
	bool ok = len <= MAX_CFG && !ferror(f);
	fclose(f);
	if (ok) { buf[len] = '\0'; ok = parse_toml_lines(cfg, buf); }
	free(buf);
	return ok;
}

bool config_load_string(struct kimv_config *cfg, const char *toml_str) {
	return toml_str ? parse_toml_lines(cfg, toml_str) : false;
}

static void mkdir_p(const char *dir) {
	if (!dir || !dir[0]) return;
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s", dir);
	for (char *p = tmp + 1; *p; p++)
		if (*p == '/') { *p = '\0'; mkdir(tmp, 0755); *p = '/'; }
	mkdir(tmp, 0755);
}

static void ensure_user_config(const char *dst_dir, const char *dst_file) {
	if (access(dst_file, F_OK) == 0) return;
	mkdir_p(dst_dir);
	FILE *out = fopen(dst_file, "wx");
	if (!out) return;
	FILE *src = fopen("/etc/kimv/config.toml", "r");
	if (src) {
		char buf[1024];
		for (size_t n; (n = fread(buf, 1, sizeof(buf), src)) > 0; ) fwrite(buf, 1, n, out);
		fclose(src);
	} else {
		fputs("# Default configuration for kimv (TOML)\n\n[options]\n"
		      "drag_and_drop = true\nfile_dialog = true\nbrowse_directory = false\n"
		      "# background = \"000000\"\n# scaling_mode = \"full\"\n"
		      "# upscaling_method = \"linear\"\n# overlay = false\n", out);
	}
	fclose(out);
}

void config_load_default_files(struct kimv_config *cfg) {
	const char *env = getenv("kimv_config"), *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	bool loaded = env && config_load_file(cfg, env);
	if (!loaded && ((xdg && xdg[0]) || (home && home[0]))) {
		char dir[512], path[576];
		snprintf(dir, sizeof(dir), (xdg && xdg[0]) ? "%s/kimv" : "%s/.config/kimv", (xdg && xdg[0]) ? xdg : home);
		snprintf(path, sizeof(path), "%s/config.toml", dir);
		ensure_user_config(dir, path);
		loaded = config_load_file(cfg, path);
	}
	if (!loaded) config_load_file(cfg, "/etc/kimv/config.toml");
	if (!cfg->suppress_default_binds) add_default_binds(cfg, false);
}

bool config_format_key(xkb_keysym_t sym, bool ctrl, bool alt, bool shift, char *out, size_t out_sz) {
	static const xkb_keysym_t skip[] = {
		XKB_KEY_NoSymbol, XKB_KEY_Shift_L, XKB_KEY_Shift_R, XKB_KEY_Control_L, XKB_KEY_Control_R,
		XKB_KEY_Alt_L, XKB_KEY_Alt_R, XKB_KEY_Super_L, XKB_KEY_Super_R, XKB_KEY_Caps_Lock,
	};
	if (!out || out_sz == 0) return false;
	for (size_t i = 0; i < ARRAY_LEN(skip); i++) if (sym == skip[i]) return false;
	char name[64];
	if (xkb_keysym_get_name(sym, name, sizeof(name)) <= 0) return false;
	if (!ctrl && !alt && !shift && name[0] && !name[1]) snprintf(out, out_sz, "%s", name);
	else snprintf(out, out_sz, "<%s%s%s%s>", ctrl ? "Ctrl+" : "", alt ? "Meta+" : "", shift ? "Shift+" : "", name);
	return true;
}

enum key_match_result config_match_key(const struct kimv_config *cfg, const char *seq, const char **out_cmd) {
	size_t slen = strlen(seq);
	if (slen == 0) return KEY_MATCH_NONE;
	bool has_prefix = false;
	for (size_t i = 0; i < cfg->binds.count; i++) {
		const char *k = cfg->binds.items[i].key;
		if (strcmp(k, seq) == 0) { if (out_cmd) *out_cmd = cfg->binds.items[i].val; return KEY_MATCH_EXACT; }
		if (strncmp(k, seq, slen) == 0) has_prefix = true;
	}
	return has_prefix ? KEY_MATCH_PREFIX : KEY_MATCH_NONE;
}

void config_split_commands(const char *cmd_line, void (*cb)(const char *cmd, void *ud), void *ud) {
	if (!cmd_line || !cb) return;
	size_t len = strlen(cmd_line), out_len = 0;
	char *buf = malloc(len + 1);
	if (!buf) return;
	char quote = 0;
	for (size_t i = 0; i <= len; i++) {
		char c = cmd_line[i];
		if (c == '\\' && quote != '\'' && i + 1 < len) {
			if (cmd_line[i + 1] != ';') buf[out_len++] = c;
			buf[out_len++] = cmd_line[++i];
		} else if ((c == '\'' || c == '"') && (!quote || quote == c)) {
			quote = quote ? 0 : c; buf[out_len++] = c;
		} else if ((c == ';' && !quote) || c == '\0') {
			buf[out_len] = '\0';
			char *s = trim_ws(buf);
			if (*s) cb(s, ud);
			out_len = 0;
		} else buf[out_len++] = c;
	}
	free(buf);
}

enum var_kind { VAR_INT, VAR_SIZE, VAR_BOOL, VAR_DBL, VAR_STR };
#define VAR(n, k, f, d) { n, VAR_##k, offsetof(struct kimv_vars, f), d }
static const struct { const char *name; enum var_kind kind; size_t off; const char *def; } var_table[] = {
	VAR("pid", INT, pid, NULL), VAR("current_file", STR, current_file, ""),
	VAR("scaling_mode", STR, scaling_mode, "full"), VAR("loading", BOOL, loading, NULL),
	VAR("current_index", SIZE, current_index, NULL), VAR("file_count", SIZE, file_count, NULL),
	VAR("width", INT, width, NULL), VAR("height", INT, height, NULL),
	VAR("scale", INT, scale_pct, NULL), VAR("slideshow_duration", DBL, slideshow_duration, NULL),
	VAR("slideshow_elapsed", DBL, slideshow_elapsed, NULL),
};
#undef VAR

static const char *format_var(size_t idx, const struct kimv_vars *v, char *buf, size_t sz) {
	const char *p = (const char *)v + var_table[idx].off;
	switch (var_table[idx].kind) {
	case VAR_INT:  snprintf(buf, sz, "%d", *(const int *)p); return buf;
	case VAR_SIZE: snprintf(buf, sz, "%zu", *(const size_t *)p); return buf;
	case VAR_BOOL: return *(const bool *)p ? "1" : "0";
	case VAR_DBL:  snprintf(buf, sz, "%.1f", *(const double *)p); return buf;
	case VAR_STR:  return *(const char *const *)p ? *(const char *const *)p : var_table[idx].def;
	}
	return "";
}

static const char *lookup_var(const char *name, const struct kimv_vars *v, char *buf, size_t sz) {
	if (strncmp(name, "imv_", 4) == 0) name += 4;
	else if (strncmp(name, "kimv_", 5) == 0) name += 5;
	else return getenv(name);
	for (size_t i = 0; i < ARRAY_LEN(var_table); i++)
		if (strcmp(name, var_table[i].name) == 0) return format_var(i, v, buf, sz);
	return NULL;
}

void config_expand_vars(const char *tmpl, const struct kimv_vars *vars, char *out, size_t out_sz) {
	if (!out || out_sz == 0) return;
	if (!tmpl || !vars) { out[0] = '\0'; return; }
	size_t oi = 0;
	for (size_t i = 0; tmpl[i] && oi + 1 < out_sz; ) {
		if (tmpl[i] == '$' && (tmpl[i + 1] == '{' || isalpha((unsigned char)tmpl[i + 1]) || tmpl[i + 1] == '_')) {
			char vname[64], valbuf[64];
			size_t vi = 0, j = i + 1;
			bool braced = (tmpl[j] == '{');
			if (braced) j++;
			while (tmpl[j] && (isalnum((unsigned char)tmpl[j]) || tmpl[j] == '_')) {
				if (vi + 1 < sizeof(vname)) vname[vi++] = tmpl[j];
				j++;
			}
			vname[vi] = '\0';
			if (!braced || tmpl[j] == '}') {
				if (braced) j++;
				const char *val = lookup_var(vname, vars, valbuf, sizeof(valbuf));
				for (size_t k = 0; val && val[k] && oi + 1 < out_sz; k++) out[oi++] = val[k];
				i = j;
				continue;
			}
		}
		out[oi++] = tmpl[i++];
	}
	out[oi] = '\0';
}

void config_export_env(const struct kimv_vars *v) {
	char valbuf[64], k1[64], k2[64];
	for (size_t i = 0; i < ARRAY_LEN(var_table); i++) {
		const char *val = format_var(i, v, valbuf, sizeof(valbuf));
		snprintf(k1, sizeof(k1), "imv_%s", var_table[i].name);
		snprintf(k2, sizeof(k2), "kimv_%s", var_table[i].name);
		setenv(k1, val, 1); setenv(k2, val, 1);
	}
}
