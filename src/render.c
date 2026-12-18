#include "render.h"
#include <kbit.h>
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define MIN_SCALE 0.01
#define MAX_SCALE 100.0

static inline double clampd(double x, double lo, double hi) {
	return (!isfinite(x) || x < lo) ? lo : (x > hi ? hi : x);
}

/* Compose user (rotation, flip_h, flip_v) after EXIF in D4: flip_h^fl then CW deg. */
static void compose_transform(const struct kimv_view *v, const struct kimv_image *img,
                              double *deg, bool *fl) {
	double eff = (isfinite(v->rotation) ? v->rotation : 0.0) + (v->flip_v ? 180.0 : 0.0);
	bool uf = v->flip_h ^ v->flip_v;
	*deg = eff + (uf ? -(double)(img ? img->exif_rot : 0) : (double)(img ? img->exif_rot : 0));
	*fl = uf ^ (img ? img->exif_flip_h : false);
}

static void rotated_dims(const struct kimv_view *v, const struct kimv_image *img,
                         double *ow, double *oh) {
	double deg = 0.0; bool fl = false;
	compose_transform(v, img, &deg, &fl);
	double rad = fmod(deg, 360.0) * (M_PI / 180.0), c = fabs(cos(rad)), s = fabs(sin(rad));
	*ow = (double)img->orig_w * c + (double)img->orig_h * s;
	*oh = (double)img->orig_w * s + (double)img->orig_h * c;
}

void view_init(struct kimv_view *v) {
	memset(v, 0, sizeof(*v));
	v->scale = 1.0; v->scaling = KIMV_SCALE_FULL; v->init_pan_x = v->init_pan_y = 0.5;
}

void view_center(struct kimv_view *v, const struct kimv_image *img, int w, int h) {
	(void)img; (void)w; (void)h;
	v->pan_x = v->pan_y = 0.0;
}

void view_reset(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h) {
	if (!isfinite(v->rotation)) v->rotation = 0.0;
	if (!img || img->orig_w <= 0 || img->orig_h <= 0 || win_w <= 0 || win_h <= 0) {
		v->scale = 1.0; v->pan_x = v->pan_y = 0.0; return;
	}
	double rw = 0.0, rh = 0.0;
	rotated_dims(v, img, &rw, &rh);
	double sx = (double)win_w / rw, sy = (double)win_h / rh;
	double sc = v->scaling == KIMV_SCALE_NONE ? 1.0
	          : v->scaling == KIMV_SCALE_SHRINK ? fmin(1.0, fmin(sx, sy))
	          : v->scaling == KIMV_SCALE_CROP ? fmax(sx, sy) : fmin(sx, sy);
	v->scale = clampd(sc, MIN_SCALE, MAX_SCALE);
	double ipx = isfinite(v->init_pan_x) ? clampd(v->init_pan_x, 0.0, 1.0) : 0.5;
	double ipy = isfinite(v->init_pan_y) ? clampd(v->init_pan_y, 0.0, 1.0) : 0.5;
	v->pan_x = (0.5 - ipx) * fmax(0.0, rw * v->scale - win_w);
	v->pan_y = (0.5 - ipy) * fmax(0.0, rh * v->scale - win_h);
}

void view_zoom(struct kimv_view *v, double steps, int win_w, int win_h, double px, double py) {
	if (!isfinite(steps)) return;
	double os = (isfinite(v->scale) && v->scale > 0.0) ? clampd(v->scale, MIN_SCALE, MAX_SCALE) : 1.0;
	if (!isfinite(v->pan_x)) v->pan_x = 0.0;
	if (!isfinite(v->pan_y)) v->pan_y = 0.0;
	double ns = clampd(os * pow(1.25, steps), MIN_SCALE, MAX_SCALE), ratio = ns / os;
	double rx = (isfinite(px) ? px : win_w * 0.5) - win_w * 0.5;
	double ry = (isfinite(py) ? py : win_h * 0.5) - win_h * 0.5;
	v->pan_x = rx - (rx - v->pan_x) * ratio;
	v->pan_y = ry - (ry - v->pan_y) * ratio;
	v->scale = ns;
}

void view_pan(struct kimv_view *v, double dx, double dy) {
	if (!isfinite(v->pan_x)) v->pan_x = 0.0;
	if (!isfinite(v->pan_y)) v->pan_y = 0.0;
	if (isfinite(dx)) v->pan_x += dx;
	if (isfinite(dy)) v->pan_y += dy;
}

void view_clamp_pan(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h) {
	if (!isfinite(v->pan_x)) v->pan_x = 0.0;
	if (!isfinite(v->pan_y)) v->pan_y = 0.0;
	v->scale = clampd(v->scale, MIN_SCALE, MAX_SCALE);
	if (!img || img->orig_w <= 0 || img->orig_h <= 0) return;
	double rw = 0.0, rh = 0.0;
	rotated_dims(v, img, &rw, &rh);
	double dw = rw * v->scale, dh = rh * v->scale;
	double mx = fmax(0.0, ((double)win_w + dw) * 0.5 - fmin(16.0, dw * 0.5));
	double my = fmax(0.0, ((double)win_h + dh) * 0.5 - fmin(16.0, dh * 0.5));
	v->pan_x = clampd(v->pan_x, -mx, mx);
	v->pan_y = clampd(v->pan_y, -my, my);
}

bool view_needs_fullres(const struct kimv_view *v, const struct kimv_image *img) {
	return img && img->is_downscaled && img->w > 0 && isfinite(v->scale) &&
	       (v->scale * (double)img->orig_w) > ((double)img->w * 1.05);
}

const char *scaling_mode_name(enum kimv_scaling m) {
	static const char *const n[] = { "none", "shrink", "full", "crop" };
	return (m >= 0 && m < KIMV_SCALE_COUNT) ? n[m] : "full";
}

const char *upscaling_mode_name(enum kimv_upscaling m) {
	static const char *const n[] = { "linear", "nearest_neighbour" };
	return (m >= 0 && m < KIMV_UPSCALE_COUNT) ? n[m] : "linear";
}

int view_wl_transform(const struct kimv_view *v, const struct kimv_image *img) {
	if (!v) return 0;
	double deg = 0.0; bool fl = false;
	compose_transform(v, img, &deg, &fl);
	double d = fmod(deg, 360.0);
	if (d < 0.0) d += 360.0;
	int q = (int)llround(d / 90.0);
	if (fabs(d - (double)q * 90.0) > 1e-4) return -1;
	static const int lut[2][4] = { {0, 1, 2, 3}, {4, 7, 6, 5} };
	return lut[fl ? 1 : 0][q & 3];
}

static void clamp_src_span(double *s0, double *s1, double max_s) {
	const double eps = 1.0 / 256.0;
	*s0 = clampd(*s0, 0.0, max_s); *s1 = clampd(*s1, 0.0, max_s);
	if (*s1 - *s0 < eps) {
		if (*s0 + eps <= max_s) *s1 = *s0 + eps;
		else { *s1 = max_s; *s0 = fmax(0.0, max_s - eps); }
	}
}

struct kimv_viewport view_calc_viewport(const struct kimv_view *v, const struct kimv_image *img,
                                        int log_w, int log_h, int scale_120) {
	struct kimv_viewport o = {0};
	if (!v || !img || !img->pixels || img->w <= 0 || img->h <= 0 || img->orig_w <= 0 ||
	    img->orig_h <= 0 || log_w <= 0 || log_h <= 0 || !isfinite(v->scale) || v->scale <= 0.0 ||
	    !isfinite(v->pan_x) || !isfinite(v->pan_y))
		return o;
	int t = view_wl_transform(v, img);
	if (t < 0 || (v->upscaling == KIMV_UPSCALE_NEAREST &&
	              v->scale * ((double)img->orig_w / (double)img->w) > 1.0)) {
		o.visible = o.needs_cpu = true; return o;
	}
	bool swap = (t & 1) != 0;
	int tw = swap ? img->h : img->w, th = swap ? img->w : img->h;
	double inv = 120.0 / (double)(scale_120 > 0 ? scale_120 : 120);
	double dw = (double)(swap ? img->orig_h : img->orig_w) * v->scale * inv;
	double dh = (double)(swap ? img->orig_w : img->orig_h) * v->scale * inv;
	double left = log_w * 0.5 + v->pan_x * inv - dw * 0.5;
	double top  = log_h * 0.5 + v->pan_y * inv - dh * 0.5;
	int dx0 = (int)clampd(floor(fmax(0.0, left)), 0.0, (double)log_w);
	int dy0 = (int)clampd(floor(fmax(0.0, top)), 0.0, (double)log_h);
	int dx1 = (int)clampd(ceil(fmin((double)log_w, left + dw)), 0.0, (double)log_w);
	int dy1 = (int)clampd(ceil(fmin((double)log_h, top + dh)), 0.0, (double)log_h);
	if (dx1 <= dx0 || dy1 <= dy0) return o;

	double sx0 = ((double)dx0 - left) * ((double)tw / dw), sx1 = ((double)dx1 - left) * ((double)tw / dw);
	double sy0 = ((double)dy0 - top)  * ((double)th / dh), sy1 = ((double)dy1 - top)  * ((double)th / dh);
	clamp_src_span(&sx0, &sx1, (double)tw);
	clamp_src_span(&sy0, &sy1, (double)th);
	return (struct kimv_viewport){
		.visible = true, .wl_transform = t,
		.dst_x = dx0, .dst_y = dy0, .dst_w = dx1 - dx0, .dst_h = dy1 - dy0,
		.src_x = sx0, .src_y = sy0, .src_w = sx1 - sx0, .src_h = sy1 - sy0,
	};
}

static inline uint32_t blend_premul(uint32_t dst, uint32_t b, uint32_t g, uint32_t r, uint32_t a) {
	if (a == 255) return 0xFF000000u | (r << 16) | (g << 8) | b;
	if (a == 0) return dst;
	uint32_t inv = 255u - a, dr = ((dst >> 16) & 255u) * inv, dg = ((dst >> 8) & 255u) * inv, db = (dst & 255u) * inv;
	uint32_t or_ = r + ((dr + 1u + (dr >> 8)) >> 8), og_ = g + ((dg + 1u + (dg >> 8)) >> 8), ob_ = b + ((db + 1u + (db >> 8)) >> 8);
	return 0xFF000000u | ((or_ > 255 ? 255 : or_) << 16) | ((og_ > 255 ? 255 : og_) << 8) | (ob_ > 255 ? 255 : ob_);
}

void render_frame(uint32_t *dst, int dst_w, int dst_h,
                  const struct kimv_image *img, const struct kimv_view *view,
                  const struct kimv_overlay_style *ov, const char *overlay_text,
                  bool cmd_active, const char *cmd_text, int cmd_cursor) {
	if (!dst || dst_w <= 0 || dst_h <= 0 || !view) return;
	uint32_t bg = 0xFF000000u | (view->bg_rgb & 0xFFFFFFu);
	for (int y = 0; y < dst_h; y++) {
		uint32_t *row = dst + (size_t)y * (size_t)dst_w;
		int yb = (y >> 4) & 1;
		for (int x = 0; x < dst_w; x++)
			row[x] = view->bg_checks ? ((((x >> 4) & 1) ^ yb) ? 0xFFC0C0C0u : 0xFF808080u) : bg;
	}
	if (img && img->pixels && img->w > 0 && img->h > 0 && img->orig_w > 0 && img->orig_h > 0 &&
	    isfinite(view->scale) && view->scale > 0.0 && isfinite(view->pan_x) && isfinite(view->pan_y)) {
		double deg = 0.0; bool flip_h = false;
		compose_transform(view, img, &deg, &flip_h);
		double rad = fmod(deg, 360.0) * (M_PI / 180.0), ca = cos(rad), sa = sin(rad);
		if (fabs(ca) < 1e-9) ca = 0.0;
		if (fabs(sa) < 1e-9) sa = 0.0;
		double sc = clampd(view->scale, MIN_SCALE, MAX_SCALE);
		double cx = dst_w * 0.5 + view->pan_x, cy = dst_h * 0.5 + view->pan_y;
		double hw = img->orig_w * sc * 0.5, hh = img->orig_h * sc * 0.5;
		double bx = hw * fabs(ca) + hh * fabs(sa), by = hw * fabs(sa) + hh * fabs(ca);
		int x0 = (int)clampd(floor(cx - bx), 0.0, dst_w), x1 = (int)clampd(ceil(cx + bx), 0.0, dst_w);
		int y0 = (int)clampd(floor(cy - by), 0.0, dst_h), y1 = (int)clampd(ceil(cy + by), 0.0, dst_h);
		double isx = ((double)img->w / img->orig_w) / sc * (flip_h ? -1.0 : 1.0);
		double isy = ((double)img->h / img->orig_h) / sc;
		double a11 = ca * isx, a12 = sa * isx, a21 = -sa * isy, a22 = ca * isy;
		int64_t du = llround(a11 * 65536.0), dv = llround(a21 * 65536.0);
		int sw = img->w, sh = img->h, sw1 = sw - 1, sh1 = sh - 1;
		int64_t mu = (int64_t)sw << 16, mv = (int64_t)sh << 16;
		size_t st = (size_t)sw * 4u;
		bool near = view->upscaling == KIMV_UPSCALE_NEAREST && sc * ((double)img->orig_w / sw) >= 1.0;
		bool alpha = (img->fmt == KIMV_PIX_ARGB32);

		for (int sy = y0; x0 < x1 && sy < y1; sy++) {
			double dy = sy + 0.5 - cy, dx0 = x0 + 0.5 - cx;
			int64_t u = llround((dx0 * a11 + dy * a12 + sw * 0.5) * 65536.0);
			int64_t v = llround((dx0 * a21 + dy * a22 + sh * 0.5) * 65536.0);
			uint32_t *row = dst + (size_t)sy * (size_t)dst_w;
			for (int sx = x0; sx < x1; sx++, u += du, v += dv) {
				if ((uint64_t)u >= (uint64_t)mu || (uint64_t)v >= (uint64_t)mv) continue;
				uint32_t c[4];
				if (near) {
					const uint8_t *p = img->pixels + (size_t)(v >> 16) * st + (size_t)(u >> 16) * 4u;
					for (int k = 0; k < 4; k++) c[k] = p[k];
				} else {
					int64_t su = u - 32768, sv = v - 32768;
					int xi = (int)(su >> 16), yi = (int)(sv >> 16);
					uint32_t fx = (uint32_t)((su >> 8) & 255), fy = (uint32_t)((sv >> 8) & 255);
					if (xi < 0) { xi = 0; fx = 0; } else if (xi >= sw1) { xi = sw1; fx = 0; }
					if (yi < 0) { yi = 0; fy = 0; } else if (yi >= sh1) { yi = sh1; fy = 0; }
					const uint8_t *r0 = img->pixels + (size_t)yi * st;
					const uint8_t *r1 = img->pixels + (size_t)(yi < sh1 ? yi + 1 : sh1) * st;
					size_t o0 = (size_t)xi * 4u, o1 = (size_t)(xi < sw1 ? xi + 1 : sw1) * 4u;
					uint32_t w00 = (256u - fx) * (256u - fy), w10 = fx * (256u - fy);
					uint32_t w01 = (256u - fx) * fy, w11 = fx * fy;
					for (int k = 0; k < (alpha ? 4 : 3); k++)
						c[k] = (r0[o0+k]*w00 + r0[o1+k]*w10 + r1[o0+k]*w01 + r1[o1+k]*w11) >> 16;
				}
				row[sx] = alpha ? blend_premul(row[sx], c[0], c[1], c[2], c[3])
				                : (0xFF000000u | (c[2] << 16) | (c[1] << 8) | c[0]);
			}
		}
	}
	int fs = (ov && ov->font_scale > 0) ? (ov->font_scale > 16 ? 16 : ov->font_scale) : 1;
	int bh = KBIT_FONT_H * fs + 8 * fs;
	if (ov && ov->visible && overlay_text && overlay_text[0])
		kbit_font_draw_bar(dst, dst_w, dst_h, ov->position_bottom ? (dst_h - bh - (cmd_active ? bh : 0)) : 0,
		                   fs, overlay_text, -1, ov->text_rgb, ov->text_alpha, ov->bg_rgb, ov->bg_alpha);
	if (cmd_active && cmd_text)
		kbit_font_draw_bar(dst, dst_w, dst_h, dst_h - bh, fs, cmd_text, cmd_cursor,
		                   0xFFFFFFu, 0xFF, 0x000000u, 0xE0);
}
