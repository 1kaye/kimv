#ifndef KIMV_CONFIG_H
#define KIMV_CONFIG_H

#include "render.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct kimv_kv { char *key, *val; };
struct kimv_kv_list { struct kimv_kv *items; size_t count, cap; };

struct kimv_config {
	int width, height;
	bool fullscreen, list_files_at_exit, loop_input, recursive;
	bool suppress_default_binds, drag_and_drop, file_dialog, file_dialog_floating, browse_directory;
	double slideshow_duration;
	enum kimv_scaling scaling;
	enum kimv_upscaling upscaling;
	bool bg_checks;
	uint32_t bg_rgb;
	double init_pan_x, init_pan_y;
	struct kimv_overlay_style overlay;
	char title_text[256], overlay_text[256], app_id[128];
	struct kimv_kv_list binds, aliases;
};

struct kimv_vars {
	int pid;
	const char *current_file, *scaling_mode;
	bool loading;
	size_t current_index, file_count;
	int width, height, scale_pct;
	double slideshow_duration, slideshow_elapsed;
};

enum key_match_result { KEY_MATCH_NONE = 0, KEY_MATCH_PREFIX, KEY_MATCH_EXACT };

void config_init(struct kimv_config *cfg);
void config_free(struct kimv_config *cfg);
void config_add_default_binds(struct kimv_config *cfg);
void config_load_default_files(struct kimv_config *cfg);
bool config_load_file(struct kimv_config *cfg, const char *path);
bool config_load_string(struct kimv_config *cfg, const char *toml_str);
void config_set_bind(struct kimv_config *cfg, const char *keys, const char *cmd);
void config_set_alias(struct kimv_config *cfg, const char *name, const char *target);
const char *config_resolve_alias(const struct kimv_config *cfg, const char *name);
bool parse_hex_rgb(const char *s, uint32_t *out_rgb);
bool parse_hex_byte(const char *s, uint8_t *out_byte);
bool parse_bg(const char *s, bool *out_checks, uint32_t *out_rgb);
bool parse_scaling_mode(const char *s, enum kimv_scaling *out);
bool parse_upscaling_mode(const char *s, enum kimv_upscaling *out);
bool config_format_key(xkb_keysym_t sym, bool ctrl, bool alt, bool shift, char *out, size_t out_sz);
enum key_match_result config_match_key(const struct kimv_config *cfg, const char *seq, const char **out_cmd);
void config_split_commands(const char *cmd_line, void (*cb)(const char *cmd, void *ud), void *ud);
void config_expand_vars(const char *tmpl, const struct kimv_vars *vars, char *out, size_t out_sz);
void config_export_env(const struct kimv_vars *vars);
#endif
