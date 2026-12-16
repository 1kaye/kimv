#ifndef KIMV_RENDER_H
#define KIMV_RENDER_H

#include "image.h"
#include <stdbool.h>
#include <stdint.h>

enum kimv_scaling {
	KIMV_SCALE_NONE = 0, KIMV_SCALE_SHRINK, KIMV_SCALE_FULL, KIMV_SCALE_CROP, KIMV_SCALE_COUNT
};
enum kimv_upscaling {
	KIMV_UPSCALE_LINEAR = 0, KIMV_UPSCALE_NEAREST, KIMV_UPSCALE_COUNT
};

struct kimv_view {
	double scale, pan_x, pan_y, rotation;
	bool flip_h, flip_v, bg_checks;
	enum kimv_scaling scaling;
	enum kimv_upscaling upscaling;
	uint32_t bg_rgb;
	double init_pan_x, init_pan_y;
};

struct kimv_overlay_style {
	bool visible, position_bottom;
	uint32_t text_rgb, bg_rgb;
	uint8_t text_alpha, bg_alpha;
	int font_scale;
};

struct kimv_viewport {
	bool visible, needs_cpu;
	int wl_transform;
	int dst_x, dst_y, dst_w, dst_h;
	double src_x, src_y, src_w, src_h;
};

void view_init(struct kimv_view *v);
void view_reset(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h);
void view_center(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h);
void view_zoom(struct kimv_view *v, double steps, int win_w, int win_h, double pivot_x, double pivot_y);
void view_pan(struct kimv_view *v, double dx, double dy);
void view_clamp_pan(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h);
bool view_needs_fullres(const struct kimv_view *v, const struct kimv_image *img);
const char *scaling_mode_name(enum kimv_scaling mode);
const char *upscaling_mode_name(enum kimv_upscaling mode);

int view_wl_transform(const struct kimv_view *v, const struct kimv_image *img);
struct kimv_viewport view_calc_viewport(const struct kimv_view *v, const struct kimv_image *img,
                                        int log_w, int log_h, int scale_120);

void render_frame(uint32_t *dst, int dst_w, int dst_h,
                  const struct kimv_image *img, const struct kimv_view *view,
                  const struct kimv_overlay_style *ov, const char *overlay_text,
                  bool cmd_active, const char *cmd_text, int cmd_cursor);

static inline void render_shutdown(void) {}
#endif
