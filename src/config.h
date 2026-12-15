#ifndef KIMV_CONFIG_H
#define KIMV_CONFIG_H

#include "render.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct kimv_bind {
	char *keys;
	char *cmd;
};

struct kimv_alias {
	char *name;
	char *target;
};

struct kimv_config {
	int width;
	int height;
	bool fullscreen;
	bool list_files_at_exit;
	bool loop_input;
	bool recursive;
	bool suppress_default_binds;
	bool drag_and_drop;
	bool browse_directory;
	double slideshow_duration;
	enum kimv_scaling scaling;
	enum kimv_upscaling upscaling;
	bool bg_checks;
	uint32_t bg_rgb;
	double init_pan_x;
	double init_pan_y;
	struct kimv_overlay_style overlay;
	char title_text[256];
	char overlay_text[256];
	char app_id[128];

	struct kimv_bind *binds;
	size_t bind_count;
	size_t bind_cap;

	struct kimv_alias *aliases;
	size_t alias_count;
	size_t alias_cap;
};

struct kimv_vars {
	int pid;
	const char *current_file;
	const char *scaling_mode;
	bool loading;
	size_t current_index; /* 1-based */
	size_t file_count;
	int width;
	int height;
	int scale_pct;
	double slideshow_duration;
	double slideshow_elapsed;
};

enum key_match_result {
	KEY_MATCH_NONE = 0,
	KEY_MATCH_PREFIX,
	KEY_MATCH_EXACT,
};

void config_init(struct kimv_config *cfg);
void config_free(struct kimv_config *cfg);
void config_add_default_binds(struct kimv_config *cfg);

/* Load config from $kimv_config, XDG config, or ~/.config/imv/config fallback. */
void config_load_default_files(struct kimv_config *cfg);
bool config_load_file(struct kimv_config *cfg, const char *path);
bool config_load_string(struct kimv_config *cfg, const char *ini_str);

void config_set_bind(struct kimv_config *cfg, const char *keys, const char *cmd);
void config_set_alias(struct kimv_config *cfg, const char *name, const char *target);
const char *config_resolve_alias(const struct kimv_config *cfg, const char *name);

/* Parse helpers shared with CLI options and runtime commands. */
bool parse_hex_rgb(const char *s, uint32_t *out_rgb);
bool parse_hex_byte(const char *s, uint8_t *out_byte);
bool parse_scaling_mode(const char *s, enum kimv_scaling *out);
bool parse_upscaling_mode(const char *s, enum kimv_upscaling *out);

/* Format an XKB key event into imv-style bind token (e.g. "q", "<Ctrl+r>", "<Left>"). */
bool config_format_key(xkb_keysym_t sym, bool ctrl, bool alt, bool shift,
                       char *out, size_t out_sz);

/* Match accumulated key sequence against binds. */
enum key_match_result config_match_key(const struct kimv_config *cfg,
                                       const char *seq, const char **out_cmd);

/* Split command string by ';' honoring single/double quotes and backslash escapes.
 * Calls cb(single_cmd, userdata) for each trimmed command. */
void config_split_commands(const char *cmd_line,
                           void (*cb)(const char *cmd, void *ud), void *ud);

/* Expand $imv_* / ${imv_*} / $kimv_* / ${kimv_*} variables without forking a shell. */
void config_expand_vars(const char *tmpl, const struct kimv_vars *vars,
                        char *out, size_t out_sz);

/* Populate process environment with $imv_* and $kimv_* variables (used before exec). */
void config_export_env(const struct kimv_vars *vars);

#endif
