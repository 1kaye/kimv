#ifndef KIMV_RENDER_H
#define KIMV_RENDER_H

#include "image.h"
#include <stdbool.h>
#include <stdint.h>

enum kimv_scaling {
	KIMV_SCALE_NONE = 0,
	KIMV_SCALE_SHRINK,
	KIMV_SCALE_FULL,
	KIMV_SCALE_CROP,
	KIMV_SCALE_COUNT
};

enum kimv_upscaling {
	KIMV_UPSCALE_LINEAR = 0,
	KIMV_UPSCALE_NEAREST,
	KIMV_UPSCALE_COUNT
};

struct kimv_view {
	double scale;          /* scale relative to img->orig_w / orig_h */
	double pan_x, pan_y;   /* offset from window center in surface pixels */
	double rotation;       /* clockwise user rotation in degrees */
	bool flip_h, flip_v;
	enum kimv_scaling scaling;
	enum kimv_upscaling upscaling;
	bool fast_preview;     /* temporary nearest pass during active drag/zoom */
	bool bg_checks;
	uint32_t bg_rgb;
	double init_pan_x;     /* 0.0..1.0, default 0.5 */
	double init_pan_y;     /* 0.0..1.0, default 0.5 */
};

struct kimv_overlay_style {
	bool visible;
	bool position_bottom;
	uint32_t text_rgb;
	uint8_t text_alpha;
	uint32_t bg_rgb;
	uint8_t bg_alpha;
	int font_scale;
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

/* Render background, transformed image, optional overlay, and optional command bar
 * into dst (XRGB8888, w*h uint32_t pixels). */
void render_frame(uint32_t *dst, int dst_w, int dst_h,
                  const struct kimv_image *img, const struct kimv_view *view,
                  const struct kimv_overlay_style *ov, const char *overlay_text,
                  bool cmd_active, const char *cmd_text, int cmd_cursor);

#endif
