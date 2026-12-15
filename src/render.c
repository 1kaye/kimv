#include "render.h"
#include "font.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MIN_SCALE 0.01
#define MAX_SCALE 100.0

void view_init(struct kimv_view *v) {
	memset(v, 0, sizeof(*v));
	v->scale = 1.0;
	v->scaling = KIMV_SCALE_FULL;
	v->upscaling = KIMV_UPSCALE_LINEAR;
	v->bg_checks = false;
	v->bg_rgb = 0x000000u;
	v->init_pan_x = 0.5;
	v->init_pan_y = 0.5;
}

static void rotated_dims(const struct kimv_view *v, const struct kimv_image *img,
                         double *out_w, double *out_h) {
	double deg = fmod(v->rotation + (double)img->exif_rot, 360.0);
	double rad = deg * (M_PI / 180.0);
	double c = fabs(cos(rad));
	double s = fabs(sin(rad));
	*out_w = (double)img->orig_w * c + (double)img->orig_h * s;
	*out_h = (double)img->orig_w * s + (double)img->orig_h * c;
}

void view_center(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h) {
	(void)img;
	(void)win_w;
	(void)win_h;
	v->pan_x = 0.0;
	v->pan_y = 0.0;
}

void view_reset(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h) {
	if (!img || img->orig_w <= 0 || img->orig_h <= 0 || win_w <= 0 || win_h <= 0) {
		v->scale = 1.0;
		v->pan_x = 0.0;
		v->pan_y = 0.0;
		return;
	}

	double rw = 0.0, rh = 0.0;
	rotated_dims(v, img, &rw, &rh);
	double sx = (double)win_w / rw;
	double sy = (double)win_h / rh;

	switch (v->scaling) {
	case KIMV_SCALE_NONE:
		v->scale = 1.0;
		break;
	case KIMV_SCALE_SHRINK:
		v->scale = fmin(1.0, fmin(sx, sy));
		break;
	case KIMV_SCALE_FULL:
		v->scale = fmin(sx, sy);
		break;
	case KIMV_SCALE_CROP:
		v->scale = fmax(sx, sy);
		break;
	default:
		v->scale = fmin(sx, sy);
		break;
	}

	if (v->scale < MIN_SCALE)
		v->scale = MIN_SCALE;
	if (v->scale > MAX_SCALE)
		v->scale = MAX_SCALE;

	/* Apply initial_pan factor (50 50 => centered). */
	double disp_w = rw * v->scale;
	double disp_h = rh * v->scale;
	v->pan_x = (0.5 - v->init_pan_x) * (disp_w > win_w ? disp_w - win_w : 0.0);
	v->pan_y = (0.5 - v->init_pan_y) * (disp_h > win_h ? disp_h - win_h : 0.0);
}

void view_zoom(struct kimv_view *v, double steps, int win_w, int win_h,
               double pivot_x, double pivot_y) {
	double old_scale = v->scale;
	/* Matches imv feel: each zoom step scales by ~1.25x */
	double factor = pow(1.25, steps);
	double new_scale = old_scale * factor;
	if (new_scale < MIN_SCALE)
		new_scale = MIN_SCALE;
	if (new_scale > MAX_SCALE)
		new_scale = MAX_SCALE;
	if (old_scale > 0.0) {
		double ratio = new_scale / old_scale;
		double rel_x = pivot_x - (double)win_w * 0.5;
		double rel_y = pivot_y - (double)win_h * 0.5;
		v->pan_x = rel_x - (rel_x - v->pan_x) * ratio;
		v->pan_y = rel_y - (rel_y - v->pan_y) * ratio;
	}
	v->scale = new_scale;
}

void view_pan(struct kimv_view *v, double dx, double dy) {
	v->pan_x += dx;
	v->pan_y += dy;
}

void view_clamp_pan(struct kimv_view *v, const struct kimv_image *img, int win_w, int win_h) {
	if (!img || img->orig_w <= 0 || img->orig_h <= 0)
		return;
	double rw = 0.0, rh = 0.0;
	rotated_dims(v, img, &rw, &rh);
	double disp_w = rw * v->scale;
	double disp_h = rh * v->scale;
	/* Match imv: allow free panning across the window while keeping >=16px visible. */
	double margin_x = fmin(16.0, disp_w * 0.5);
	double margin_y = fmin(16.0, disp_h * 0.5);
	double max_x = fmax(0.0, ((double)win_w + disp_w) * 0.5 - margin_x);
	double max_y = fmax(0.0, ((double)win_h + disp_h) * 0.5 - margin_y);
	if (v->pan_x > max_x) v->pan_x = max_x;
	if (v->pan_x < -max_x) v->pan_x = -max_x;
	if (v->pan_y > max_y) v->pan_y = max_y;
	if (v->pan_y < -max_y) v->pan_y = -max_y;
}

bool view_needs_fullres(const struct kimv_view *v, const struct kimv_image *img) {
	if (!img || !img->is_downscaled || img->w <= 0)
		return false;
	return (v->scale * (double)img->orig_w) > ((double)img->w * 1.05);
}

const char *scaling_mode_name(enum kimv_scaling mode) {
	switch (mode) {
	case KIMV_SCALE_NONE:   return "none";
	case KIMV_SCALE_SHRINK: return "shrink";
	case KIMV_SCALE_FULL:   return "full";
	case KIMV_SCALE_CROP:   return "crop";
	default:                return "full";
	}
}

const char *upscaling_mode_name(enum kimv_upscaling mode) {
	switch (mode) {
	case KIMV_UPSCALE_LINEAR:  return "linear";
	case KIMV_UPSCALE_NEAREST: return "nearest_neighbour";
	default:                   return "linear";
	}
}

static void fill_rect_bg(uint32_t *dst, int dst_w, int x0, int y0, int x1, int y1,
                         bool checks, uint32_t rgb) {
	if (x0 >= x1 || y0 >= y1)
		return;
	if (!checks) {
		uint32_t px = 0xFF000000u | (rgb & 0xFFFFFFu);
		if (px == 0xFF000000u && x0 == 0 && x1 == dst_w) {
			memset(dst + (size_t)y0 * (size_t)dst_w, 0,
			       (size_t)(y1 - y0) * (size_t)dst_w * sizeof(uint32_t));
			return;
		}
		for (int y = y0; y < y1; y++) {
			uint32_t *row = dst + (size_t)y * (size_t)dst_w;
			for (int x = x0; x < x1; x++)
				row[x] = px;
		}
		return;
	}

	const uint32_t c0 = 0xFF808080u;
	const uint32_t c1 = 0xFFC0C0C0u;
	for (int y = y0; y < y1; y++) {
		uint32_t *row = dst + (size_t)y * (size_t)dst_w;
		int ybit = (y >> 4) & 1;
		for (int x = x0; x < x1; x++)
			row[x] = (((x >> 4) & 1) ^ ybit) ? c1 : c0;
	}
}

static inline uint64_t load_bgr24_64(const uint8_t *p) {
	/* Pack (R, G, B) into 20-bit lanes: fits 255 * 4096 without overflow. */
	return ((uint64_t)p[2] << 40) | ((uint64_t)p[1] << 20) | (uint64_t)p[0];
}

struct x_tap {
	uint32_t off0;
	uint32_t off1;
	uint8_t fx; /* 0..64 */
};

static inline uint32_t blend_bgra_over_xrgb(uint32_t dst, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
	if (a == 255)
		return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
	if (a == 0)
		return dst;
	uint32_t inv = 255u - a;
	uint32_t dr = (dst >> 16) & 0xFFu;
	uint32_t dg = (dst >> 8) & 0xFFu;
	uint32_t db = dst & 0xFFu;
	uint32_t vr = r * a + dr * inv;
	uint32_t vg = g * a + dg * inv;
	uint32_t vb = b * a + db * inv;
	/* Exact division by 255 for 0..65025 without slow hardware idiv. */
	uint32_t or_ = (vr + 1u + (vr >> 8)) >> 8;
	uint32_t og_ = (vg + 1u + (vg >> 8)) >> 8;
	uint32_t ob_ = (vb + 1u + (vb >> 8)) >> 8;
	return 0xFF000000u | (or_ << 16) | (og_ << 8) | ob_;
}

struct bilinear_job {
	uint32_t *dst;
	int dst_w, x0, span, y0, y1;
	const uint8_t *src;
	int sh_m1;
	size_t sstride;
	int64_t v_fp, dv_dy;
	const struct x_tap *taps;
	bool is_bgra;
};

static void render_bilinear_slice(const struct bilinear_job *j, int sy0, int sy1) {
	int64_t v = j->v_fp + (int64_t)(sy0 - j->y0) * j->dv_dy;
	int sh_m1 = j->sh_m1;
	size_t sstride = j->sstride;
	const uint8_t *src = j->src;
	const struct x_tap *taps = j->taps;
	int span = j->span;

	if (!j->is_bgra) {
		for (int sy = sy0; sy < sy1; sy++, v += j->dv_dy) {
			int64_t sv = v - 32768;
			int yi = (int)(sv >> 16);
			uint32_t fy = (uint32_t)((sv >> 10) & 63);
			if (yi < 0) { yi = 0; fy = 0; }
			else if (yi >= sh_m1) { yi = sh_m1; fy = 0; }
			int yi1 = (yi < sh_m1) ? yi + 1 : sh_m1;
			uint32_t ify = 64u - fy;

			const uint8_t *r0 = src + (size_t)yi * sstride;
			const uint8_t *r1 = src + (size_t)yi1 * sstride;
			uint32_t *row = j->dst + (size_t)sy * (size_t)j->dst_w + j->x0;

			for (int i = 0; i < span; i++) {
				uint32_t fx = taps[i].fx;
				uint32_t ifx = 64u - fx;
				uint32_t o0 = taps[i].off0;
				uint32_t o1 = taps[i].off1;

				uint64_t c = load_bgr24_64(r0 + o0) * (uint64_t)(ifx * ify)
				           + load_bgr24_64(r0 + o1) * (uint64_t)(fx  * ify)
				           + load_bgr24_64(r1 + o0) * (uint64_t)(ifx * fy)
				           + load_bgr24_64(r1 + o1) * (uint64_t)(fx  * fy);

				uint32_t b = (uint32_t)(c >> 12) & 0xFFu;
				uint32_t g = (uint32_t)(c >> 32) & 0xFFu;
				uint32_t r = (uint32_t)(c >> 52) & 0xFFu;
				row[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
			}
		}
	} else {
		for (int sy = sy0; sy < sy1; sy++, v += j->dv_dy) {
			int64_t sv = v - 32768;
			int yi = (int)(sv >> 16);
			uint32_t fy = (uint32_t)((sv >> 10) & 63);
			if (yi < 0) { yi = 0; fy = 0; }
			else if (yi >= sh_m1) { yi = sh_m1; fy = 0; }
			int yi1 = (yi < sh_m1) ? yi + 1 : sh_m1;
			uint32_t ify = 64u - fy;

			const uint8_t *r0 = src + (size_t)yi * sstride;
			const uint8_t *r1 = src + (size_t)yi1 * sstride;
			uint32_t *row = j->dst + (size_t)sy * (size_t)j->dst_w + j->x0;

			for (int i = 0; i < span; i++) {
				uint32_t fx = taps[i].fx;
				uint32_t ifx = 64u - fx;
				uint32_t o0 = taps[i].off0;
				uint32_t o1 = taps[i].off1;
				uint32_t w00 = ifx * ify, w10 = fx * ify, w01 = ifx * fy, w11 = fx * fy;

				const uint8_t *p00 = r0 + o0, *p10 = r0 + o1;
				const uint8_t *p01 = r1 + o0, *p11 = r1 + o1;

				uint64_t c = load_bgr24_64(p00) * (uint64_t)w00
				           + load_bgr24_64(p10) * (uint64_t)w10
				           + load_bgr24_64(p01) * (uint64_t)w01
				           + load_bgr24_64(p11) * (uint64_t)w11;
				uint32_t a = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11) >> 12;
				row[i] = blend_bgra_over_xrgb(row[i],
				                              (uint8_t)((c >> 12) & 0xFFu),
				                              (uint8_t)((c >> 32) & 0xFFu),
				                              (uint8_t)((c >> 52) & 0xFFu),
				                              (uint8_t)a);
			}
		}
	}
}

/* Tiny persistent worker pool (up to 3 helpers + main = 4 stripes) for smooth
 * full-bilinear zoom/pan at 144-240+ FPS with ~0 extra RAM and 0% idle CPU. */
#define MAX_WORKERS 3

static struct {
	pthread_mutex_t mu;
	pthread_cond_t cv_start;
	pthread_cond_t cv_done;
	pthread_t tids[MAX_WORKERS];
	int n_workers;
	bool initialized;
	bool stop;
	unsigned gen;
	int active_workers;
	const struct bilinear_job *job;
} pool = {
	.mu = PTHREAD_MUTEX_INITIALIZER,
	.cv_start = PTHREAD_COND_INITIALIZER,
	.cv_done = PTHREAD_COND_INITIALIZER,
};

static void *worker_main(void *arg) {
	int id = (int)(intptr_t)arg; /* 1..n_workers */
	unsigned seen = 0;

	pthread_mutex_lock(&pool.mu);
	for (;;) {
		while (!pool.stop && pool.gen == seen)
			pthread_cond_wait(&pool.cv_start, &pool.mu);
		if (pool.stop)
			break;
		seen = pool.gen;
		const struct bilinear_job *j = pool.job;
		int total_threads = pool.n_workers + 1;
		pthread_mutex_unlock(&pool.mu);

		int rows = j->y1 - j->y0;
		int sy0 = j->y0 + (rows * id) / total_threads;
		int sy1 = j->y0 + (rows * (id + 1)) / total_threads;
		if (sy0 < sy1)
			render_bilinear_slice(j, sy0, sy1);

		pthread_mutex_lock(&pool.mu);
		if (--pool.active_workers == 0)
			pthread_cond_signal(&pool.cv_done);
	}
	pthread_mutex_unlock(&pool.mu);
	return NULL;
}

static void pool_init_once(void) {
	if (pool.initialized)
		return;
	pool.initialized = true;
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	int nw = (ncpu > 1) ? (int)(ncpu - 1) : 0;
	if (nw > MAX_WORKERS) nw = MAX_WORKERS;

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	/* Keep worker stacks minimal (128 KB) so virtual/RSS footprint stays tiny. */
	pthread_attr_setstacksize(&attr, 128u * 1024u);
	for (int i = 0; i < nw; i++) {
		if (pthread_create(&pool.tids[pool.n_workers], &attr, worker_main,
		                   (void *)(intptr_t)(pool.n_workers + 1)) == 0) {
			pool.n_workers++;
		}
	}
	pthread_attr_destroy(&attr);
}

static void run_bilinear_parallel(const struct bilinear_job *j) {
	int rows = j->y1 - j->y0;
	if (rows <= 0 || j->span <= 0)
		return;
	/* Skip thread wakeup overhead for small viewports. */
	if ((int64_t)rows * (int64_t)j->span < 131072) {
		render_bilinear_slice(j, j->y0, j->y1);
		return;
	}
	pool_init_once();
	if (pool.n_workers == 0) {
		render_bilinear_slice(j, j->y0, j->y1);
		return;
	}

	pthread_mutex_lock(&pool.mu);
	pool.job = j;
	pool.active_workers = pool.n_workers;
	pool.gen++;
	pthread_cond_broadcast(&pool.cv_start);
	pthread_mutex_unlock(&pool.mu);

	/* Main thread processes band 0 concurrently with workers 1..n_workers. */
	int total_threads = pool.n_workers + 1;
	int sy1 = j->y0 + rows / total_threads;
	if (j->y0 < sy1)
		render_bilinear_slice(j, j->y0, sy1);

	pthread_mutex_lock(&pool.mu);
	while (pool.active_workers > 0)
		pthread_cond_wait(&pool.cv_done, &pool.mu);
	pthread_mutex_unlock(&pool.mu);
}

void render_shutdown(void) {
	if (!pool.initialized)
		return;
	pthread_mutex_lock(&pool.mu);
	pool.stop = true;
	pthread_cond_broadcast(&pool.cv_start);
	pthread_mutex_unlock(&pool.mu);
	for (int i = 0; i < pool.n_workers; i++)
		pthread_join(pool.tids[i], NULL);
	pool.n_workers = 0;
	pool.initialized = false;
	pool.stop = false;
}

/* Fast path for unrotated opaque BGR24 (99% of zoom/pan):
 * precomputes X taps once per frame, zero branches in inner pixel loop,
 * and 64-bit SWAR blends all 3 RGB channels in 1 multiply per tap. */
static void draw_image_aligned_bgr24(uint32_t *dst, int dst_w,
                                     int x0, int y0, int x1, int y1,
                                     double cx, double cy,
                                     double inv_sx, double inv_sy,
                                     const struct kimv_image *img,
                                     bool use_nearest) {
	const uint8_t *src = img->pixels;
	int sw = img->w;
	int sh = img->h;
	int sw_m1 = sw - 1;
	int sh_m1 = sh - 1;
	size_t sstride = (size_t)sw * 3u;
	int span = x1 - x0;
	if (span <= 0)
		return;

	int64_t du_dx = llround(inv_sx * 65536.0);
	int64_t dv_dy = llround(inv_sy * 65536.0);
	double u_start = (((double)x0 + 0.5) - cx) * inv_sx + (double)sw * 0.5;
	double v_start = (((double)y0 + 0.5) - cy) * inv_sy + (double)sh * 0.5;
	int64_t u_fp = llround(u_start * 65536.0);
	int64_t v_fp = llround(v_start * 65536.0);
	int64_t max_u_fp = (int64_t)sw << 16;
	int64_t max_v_fp = (int64_t)sh << 16;

	/* Tighten x0..x1 and y0..y1 so every pixel inside is strictly in bounds. */
	while (x0 < x1 && (uint64_t)u_fp >= (uint64_t)max_u_fp) {
		x0++;
		u_fp += du_dx;
	}
	while (x1 > x0) {
		int64_t u_last = u_fp + (int64_t)(x1 - x0 - 1) * du_dx;
		if ((uint64_t)u_last < (uint64_t)max_u_fp)
			break;
		x1--;
	}
	while (y0 < y1 && (uint64_t)v_fp >= (uint64_t)max_v_fp) {
		y0++;
		v_fp += dv_dy;
	}
	while (y1 > y0) {
		int64_t v_last = v_fp + (int64_t)(y1 - y0 - 1) * dv_dy;
		if ((uint64_t)v_last < (uint64_t)max_v_fp)
			break;
		y1--;
	}
	span = x1 - x0;
	if (span <= 0 || y0 >= y1)
		return;

	/* Exact 1:1 unflipped copy path (zero interpolation when scale == 100%). */
	if (du_dx == 65536 && dv_dy == 65536) {
		int iu0 = (int)(u_fp >> 16);
		int iv0 = (int)(v_fp >> 16);
		if (iu0 >= 0 && iu0 + span <= sw && iv0 >= 0 && iv0 + (y1 - y0) <= sh) {
			for (int sy = y0; sy < y1; sy++) {
				uint32_t *row = dst + (size_t)sy * (size_t)dst_w + x0;
				const uint8_t *s = src + (size_t)(iv0 + (sy - y0)) * sstride + (size_t)iu0 * 3u;
				for (int i = 0; i < span; i++, s += 3)
					row[i] = 0xFF000000u | ((uint32_t)s[2] << 16) | ((uint32_t)s[1] << 8) | s[0];
			}
			return;
		}
	}

	if (use_nearest) {
		uint32_t stack_x[4096];
		uint32_t *xoff = (span <= 4096) ? stack_x : malloc((size_t)span * sizeof(uint32_t));
		if (!xoff) return;
		int64_t u = u_fp;
		for (int i = 0; i < span; i++, u += du_dx) {
			int iu = (int)(u >> 16);
			if (iu < 0) iu = 0;
			else if (iu > sw_m1) iu = sw_m1;
			xoff[i] = (uint32_t)iu * 3u;
		}
		int64_t v = v_fp;
		for (int sy = y0; sy < y1; sy++, v += dv_dy) {
			int iv = (int)(v >> 16);
			if (iv < 0) iv = 0;
			else if (iv > sh_m1) iv = sh_m1;
			const uint8_t *srow = src + (size_t)iv * sstride;
			uint32_t *row = dst + (size_t)sy * (size_t)dst_w + x0;
			for (int i = 0; i < span; i++) {
				const uint8_t *p = srow + xoff[i];
				row[i] = 0xFF000000u | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
			}
		}
		if (xoff != stack_x) free(xoff);
		return;
	}

	struct x_tap stack_taps[4096];
	struct x_tap *taps = (span <= 4096) ? stack_taps : malloc((size_t)span * sizeof(*taps));
	if (!taps) return;

	int64_t u = u_fp;
	for (int i = 0; i < span; i++, u += du_dx) {
		int64_t su = u - 32768;
		int xi = (int)(su >> 16);
		uint8_t fx = (uint8_t)((su >> 10) & 63); /* 6-bit subpixel weight (0..63) */
		if (xi < 0) { xi = 0; fx = 0; }
		else if (xi >= sw_m1) { xi = sw_m1; fx = 0; }
		int xi1 = (xi < sw_m1) ? xi + 1 : sw_m1;
		taps[i].off0 = (uint32_t)xi * 3u;
		taps[i].off1 = (uint32_t)xi1 * 3u;
		taps[i].fx = fx;
	}

	struct bilinear_job job = {
		.dst = dst, .dst_w = dst_w, .x0 = x0, .span = span, .y0 = y0, .y1 = y1,
		.src = src, .sh_m1 = sh_m1, .sstride = sstride,
		.v_fp = v_fp, .dv_dy = dv_dy, .taps = taps, .is_bgra = false,
	};
	run_bilinear_parallel(&job);

	if (taps != stack_taps) free(taps);
}

/* Fast path for unrotated (0/180 deg) BGRA32 (RGBA PNG, WebP, GIF). */
static void draw_image_aligned_bgra32(uint32_t *dst, int dst_w,
                                      int x0, int y0, int x1, int y1,
                                      double cx, double cy,
                                      double inv_sx, double inv_sy,
                                      const struct kimv_image *img,
                                      bool use_nearest) {
	const uint8_t *src = img->pixels;
	int sw = img->w;
	int sh = img->h;
	int sw_m1 = sw - 1;
	int sh_m1 = sh - 1;
	size_t sstride = (size_t)sw * 4u;

	int64_t du_dx = llround(inv_sx * 65536.0);
	int64_t dv_dy = llround(inv_sy * 65536.0);
	double u_start = (((double)x0 + 0.5) - cx) * inv_sx + (double)sw * 0.5;
	double v_start = (((double)y0 + 0.5) - cy) * inv_sy + (double)sh * 0.5;
	int64_t u_fp = llround(u_start * 65536.0);
	int64_t v_fp = llround(v_start * 65536.0);
	int64_t max_u_fp = (int64_t)sw << 16;
	int64_t max_v_fp = (int64_t)sh << 16;

	while (x0 < x1 && (uint64_t)u_fp >= (uint64_t)max_u_fp) { x0++; u_fp += du_dx; }
	while (x1 > x0) {
		int64_t u_last = u_fp + (int64_t)(x1 - x0 - 1) * du_dx;
		if ((uint64_t)u_last < (uint64_t)max_u_fp) break;
		x1--;
	}
	while (y0 < y1 && (uint64_t)v_fp >= (uint64_t)max_v_fp) { y0++; v_fp += dv_dy; }
	while (y1 > y0) {
		int64_t v_last = v_fp + (int64_t)(y1 - y0 - 1) * dv_dy;
		if ((uint64_t)v_last < (uint64_t)max_v_fp) break;
		y1--;
	}
	int span = x1 - x0;
	if (span <= 0 || y0 >= y1)
		return;

	if (use_nearest) {
		uint32_t stack_x[4096];
		uint32_t *xoff = (span <= 4096) ? stack_x : malloc((size_t)span * sizeof(uint32_t));
		if (!xoff) return;
		int64_t u = u_fp;
		for (int i = 0; i < span; i++, u += du_dx) {
			int iu = (int)(u >> 16);
			if (iu < 0) iu = 0;
			else if (iu > sw_m1) iu = sw_m1;
			xoff[i] = (uint32_t)iu * 4u;
		}
		int64_t v = v_fp;
		for (int sy = y0; sy < y1; sy++, v += dv_dy) {
			int iv = (int)(v >> 16);
			if (iv < 0) iv = 0;
			else if (iv > sh_m1) iv = sh_m1;
			const uint8_t *srow = src + (size_t)iv * sstride;
			uint32_t *row = dst + (size_t)sy * (size_t)dst_w + x0;
			for (int i = 0; i < span; i++) {
				const uint8_t *p = srow + xoff[i];
				row[i] = blend_bgra_over_xrgb(row[i], p[0], p[1], p[2], p[3]);
			}
		}
		if (xoff != stack_x) free(xoff);
		return;
	}

	struct x_tap stack_taps[4096];
	struct x_tap *taps = (span <= 4096) ? stack_taps : malloc((size_t)span * sizeof(*taps));
	if (!taps) return;

	int64_t u = u_fp;
	for (int i = 0; i < span; i++, u += du_dx) {
		int64_t su = u - 32768;
		int xi = (int)(su >> 16);
		uint8_t fx = (uint8_t)((su >> 10) & 63);
		if (xi < 0) { xi = 0; fx = 0; }
		else if (xi >= sw_m1) { xi = sw_m1; fx = 0; }
		int xi1 = (xi < sw_m1) ? xi + 1 : sw_m1;
		taps[i].off0 = (uint32_t)xi * 4u;
		taps[i].off1 = (uint32_t)xi1 * 4u;
		taps[i].fx = fx;
	}

	struct bilinear_job job = {
		.dst = dst, .dst_w = dst_w, .x0 = x0, .span = span, .y0 = y0, .y1 = y1,
		.src = src, .sh_m1 = sh_m1, .sstride = sstride,
		.v_fp = v_fp, .dv_dy = dv_dy, .taps = taps, .is_bgra = true,
	};
	run_bilinear_parallel(&job);
	if (taps != stack_taps) free(taps);
}

static void draw_image(uint32_t *dst, int dst_w, int dst_h,
                       const struct kimv_image *img, const struct kimv_view *view) {
	if (!img || !img->pixels || img->w <= 0 || img->h <= 0 || view->scale <= 0.0) {
		fill_rect_bg(dst, dst_w, 0, 0, dst_w, dst_h, view->bg_checks, view->bg_rgb);
		return;
	}

	double deg = fmod(view->rotation + (double)img->exif_rot, 360.0);
	double rad = deg * (M_PI / 180.0);
	double cos_a = cos(rad);
	double sin_a = sin(rad);

	/* Snap near-cardinal angles to exact 0/+-1 to keep axis-aligned lines razor sharp. */
	if (fabs(cos_a) < 1e-9) cos_a = 0.0;
	if (fabs(sin_a) < 1e-9) sin_a = 0.0;

	bool flip_h = view->flip_h ^ img->exif_flip_h;
	bool flip_v = view->flip_v;

	double cx = (double)dst_w * 0.5 + view->pan_x;
	double cy = (double)dst_h * 0.5 + view->pan_y;

	/* Compute tight screen bounding box from the 4 transformed image corners. */
	double hw = (double)img->orig_w * view->scale * 0.5;
	double hh = (double)img->orig_h * view->scale * 0.5;
	double corners[4][2] = { {-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh} };
	double min_x = 1e30, max_x = -1e30, min_y = 1e30, max_y = -1e30;
	for (int i = 0; i < 4; i++) {
		double sx = cx + corners[i][0] * cos_a - corners[i][1] * sin_a;
		double sy = cy + corners[i][0] * sin_a + corners[i][1] * cos_a;
		if (sx < min_x) min_x = sx;
		if (sx > max_x) max_x = sx;
		if (sy < min_y) min_y = sy;
		if (sy > max_y) max_y = sy;
	}

	int x0 = (int)floor(min_x);
	int x1 = (int)ceil(max_x);
	int y0 = (int)floor(min_y);
	int y1 = (int)ceil(max_y);
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > dst_w) x1 = dst_w;
	if (y1 > dst_h) y1 = dst_h;

	double inv_sx = ((double)img->w / (double)img->orig_w) / view->scale;
	double inv_sy = ((double)img->h / (double)img->orig_h) / view->scale;
	if (flip_h) inv_sx = -inv_sx;
	if (flip_v) inv_sy = -inv_sy;

	double eff_scale = view->scale * ((double)img->orig_w / (double)img->w);
	bool use_nearest = (view->upscaling == KIMV_UPSCALE_NEAREST && eff_scale >= 1.0);
	bool has_alpha = (img->fmt == KIMV_PIX_BGRA32);

	/* Fast path: unrotated (0 deg) or 180 deg for both BGR24 and BGRA32. */
	if (sin_a == 0.0) {
		if (x0 >= x1 || y0 >= y1) {
			fill_rect_bg(dst, dst_w, 0, 0, dst_w, dst_h, view->bg_checks, view->bg_rgb);
			return;
		}
		if (cos_a < 0.0) {
			inv_sx = -inv_sx;
			inv_sy = -inv_sy;
		}
		if (!has_alpha) {
			/* Fill only the 4 margins outside the opaque image rect. */
			fill_rect_bg(dst, dst_w, 0, 0, dst_w, y0, view->bg_checks, view->bg_rgb);
			fill_rect_bg(dst, dst_w, 0, y1, dst_w, dst_h, view->bg_checks, view->bg_rgb);
			fill_rect_bg(dst, dst_w, 0, y0, x0, y1, view->bg_checks, view->bg_rgb);
			fill_rect_bg(dst, dst_w, x1, y0, dst_w, y1, view->bg_checks, view->bg_rgb);
			if (min_x > x0) fill_rect_bg(dst, dst_w, x0, y0, x0 + 1, y1, view->bg_checks, view->bg_rgb);
			if (max_x < x1) fill_rect_bg(dst, dst_w, x1 - 1, y0, x1, y1, view->bg_checks, view->bg_rgb);
			if (min_y > y0) fill_rect_bg(dst, dst_w, x0, y0, x1, y0 + 1, view->bg_checks, view->bg_rgb);
			if (max_y < y1) fill_rect_bg(dst, dst_w, x0, y1 - 1, x1, y1, view->bg_checks, view->bg_rgb);
			draw_image_aligned_bgr24(dst, dst_w, x0, y0, x1, y1,
			                         cx, cy, inv_sx, inv_sy, img, use_nearest);
		} else {
			fill_rect_bg(dst, dst_w, 0, 0, dst_w, dst_h, view->bg_checks, view->bg_rgb);
			draw_image_aligned_bgra32(dst, dst_w, x0, y0, x1, y1,
			                          cx, cy, inv_sx, inv_sy, img, use_nearest);
		}
		return;
	}

	fill_rect_bg(dst, dst_w, 0, 0, dst_w, dst_h, view->bg_checks, view->bg_rgb);
	if (x0 >= x1 || y0 >= y1)
		return;

	/* Inverse affine matrix: screen (dx, dy) -> source (u, v). */
	double a11 =  cos_a * inv_sx;
	double a12 =  sin_a * inv_sx;
	double a21 = -sin_a * inv_sy;
	double a22 =  cos_a * inv_sy;

	const uint8_t *src = img->pixels;
	int sw = img->w;
	int sh = img->h;
	int bpp = (int)img->fmt;
	size_t sstride = (size_t)sw * (size_t)bpp;

	/* 16.16 fixed-point stepping along each scanline for high FPS on CPU. */
	int64_t du_dx = llround(a11 * 65536.0);
	int64_t dv_dx = llround(a21 * 65536.0);
	int64_t max_u_fp = ((int64_t)sw << 16);
	int64_t max_v_fp = ((int64_t)sh << 16);

	if (use_nearest) {
		for (int sy = y0; sy < y1; sy++) {
			double dy = ((double)sy + 0.5) - cy;
			double dx0 = ((double)x0 + 0.5) - cx;
			double u0 = dx0 * a11 + dy * a12 + (double)sw * 0.5;
			double v0 = dx0 * a21 + dy * a22 + (double)sh * 0.5;
			int64_t u_fp = llround(u0 * 65536.0);
			int64_t v_fp = llround(v0 * 65536.0);
			uint32_t *row = dst + (size_t)sy * (size_t)dst_w;

			if (!has_alpha) {
				for (int sx = x0; sx < x1; sx++, u_fp += du_dx, v_fp += dv_dx) {
					if ((uint64_t)u_fp >= (uint64_t)max_u_fp ||
					    (uint64_t)v_fp >= (uint64_t)max_v_fp)
						continue;
					int iu = (int)(u_fp >> 16);
					int iv = (int)(v_fp >> 16);
					const uint8_t *p = src + (size_t)iv * sstride + (size_t)iu * 3;
					row[sx] = 0xFF000000u | ((uint32_t)p[2] << 16) |
					          ((uint32_t)p[1] << 8) | p[0];
				}
			} else {
				for (int sx = x0; sx < x1; sx++, u_fp += du_dx, v_fp += dv_dx) {
					if ((uint64_t)u_fp >= (uint64_t)max_u_fp ||
					    (uint64_t)v_fp >= (uint64_t)max_v_fp)
						continue;
					int iu = (int)(u_fp >> 16);
					int iv = (int)(v_fp >> 16);
					const uint8_t *p = src + (size_t)iv * sstride + (size_t)iu * 4;
					row[sx] = blend_bgra_over_xrgb(row[sx], p[0], p[1], p[2], p[3]);
				}
			}
		}
	} else {
		/* Bilinear sampling (pixel centers at integer + 0.5). */
		int sw_m1 = sw - 1;
		int sh_m1 = sh - 1;
		for (int sy = y0; sy < y1; sy++) {
			double dy = ((double)sy + 0.5) - cy;
			double dx0 = ((double)x0 + 0.5) - cx;
			double u0 = dx0 * a11 + dy * a12 + (double)sw * 0.5;
			double v0 = dx0 * a21 + dy * a22 + (double)sh * 0.5;
			int64_t u_fp = llround(u0 * 65536.0);
			int64_t v_fp = llround(v0 * 65536.0);
			uint32_t *row = dst + (size_t)sy * (size_t)dst_w;

			for (int sx = x0; sx < x1; sx++, u_fp += du_dx, v_fp += dv_dx) {
				if ((uint64_t)u_fp >= (uint64_t)max_u_fp ||
				    (uint64_t)v_fp >= (uint64_t)max_v_fp)
					continue;

				int64_t su = u_fp - 32768;
				int64_t sv = v_fp - 32768;
				int x_i = (int)(su >> 16);
				int y_i = (int)(sv >> 16);
				uint32_t fx = (uint32_t)((su >> 8) & 0xFF);
				uint32_t fy = (uint32_t)((sv >> 8) & 0xFF);

				if (x_i < 0) { x_i = 0; fx = 0; }
				else if (x_i >= sw_m1) { x_i = sw_m1; fx = 0; }
				if (y_i < 0) { y_i = 0; fy = 0; }
				else if (y_i >= sh_m1) { y_i = sh_m1; fy = 0; }

				int x_i1 = x_i < sw_m1 ? x_i + 1 : sw_m1;
				int y_i1 = y_i < sh_m1 ? y_i + 1 : sh_m1;

				uint32_t ifx = 256u - fx;
				uint32_t ify = 256u - fy;
				uint32_t w00 = ifx * ify;
				uint32_t w10 = fx * ify;
				uint32_t w01 = ifx * fy;
				uint32_t w11 = fx * fy;

				const uint8_t *r0 = src + (size_t)y_i * sstride;
				const uint8_t *r1 = src + (size_t)y_i1 * sstride;
				const uint8_t *p00 = r0 + (size_t)x_i * (size_t)bpp;
				const uint8_t *p10 = r0 + (size_t)x_i1 * (size_t)bpp;
				const uint8_t *p01 = r1 + (size_t)x_i * (size_t)bpp;
				const uint8_t *p11 = r1 + (size_t)x_i1 * (size_t)bpp;

				uint32_t b = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) >> 16;
				uint32_t g = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) >> 16;
				uint32_t r = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) >> 16;

				if (!has_alpha) {
					row[sx] = 0xFF000000u | (r << 16) | (g << 8) | b;
				} else {
					uint32_t a = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11) >> 16;
					row[sx] = blend_bgra_over_xrgb(row[sx], (uint8_t)b, (uint8_t)g, (uint8_t)r, (uint8_t)a);
				}
			}
		}
	}
}

void render_frame(uint32_t *dst, int dst_w, int dst_h,
                  const struct kimv_image *img, const struct kimv_view *view,
                  const struct kimv_overlay_style *ov, const char *overlay_text,
                  bool cmd_active, const char *cmd_text, int cmd_cursor) {
	if (!dst || dst_w <= 0 || dst_h <= 0 || !view)
		return;

	draw_image(dst, dst_w, dst_h, img, view);

	int fscale = (ov && ov->font_scale > 0) ? ov->font_scale : 1;
	int bar_h = KIMV_FONT_H * fscale + 8 * fscale;

	if (ov && ov->visible && overlay_text && overlay_text[0] != '\0') {
		int y_top = ov->position_bottom
			? (dst_h - bar_h - (cmd_active ? bar_h : 0))
			: 0;
		font_draw_bar(dst, dst_w, dst_h, y_top, fscale,
		              overlay_text, -1,
		              ov->text_rgb, ov->text_alpha,
		              ov->bg_rgb, ov->bg_alpha);
	}

	if (cmd_active && cmd_text) {
		int y_top = dst_h - bar_h;
		font_draw_bar(dst, dst_w, dst_h, y_top, fscale,
		              cmd_text, cmd_cursor,
		              0xFFFFFFu, 0xFF, 0x000000u, 0xE0);
	}
}
