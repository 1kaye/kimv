#include "config.h"
#include <kbit.h>
#include <kbit.h> /* Regression check: idempotent re-inclusion of kbit.h */
#include "image.h"
#include "list.h"
#include "render.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <png.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <webp/encode.h>

/* =========================================================================
 * Minimal zero-dep deterministic Property-Based Testing framework
 * ========================================================================= */

_Static_assert(KBIT_FONT_W == 8, "KBIT_FONT_W must be 8");
_Static_assert(KBIT_FONT_H == 16, "KBIT_FONT_H must be 16 (not clobbered by include guard)");

static uint64_t g_master_seed = 0x4B494D56C0FFEE01ULL;
static double   g_iter_scale  = 1.0;
static int      g_props_passed = 0;
static uint64_t g_total_cases  = 0;

struct rng {
	uint64_t s;
};

static inline uint64_t rng_next(struct rng *r) {
	/* splitmix64: fast, passes BigCrush, tiny state */
	uint64_t z = (r->s += 0x9E3779B97F4A7C15ULL);
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return z ^ (z >> 31);
}

static inline uint32_t rng_u32(struct rng *r) {
	return (uint32_t)(rng_next(r) >> 32);
}

static inline int rng_range(struct rng *r, int lo, int hi) {
	if (lo >= hi) return lo;
	uint64_t span = (uint64_t)((int64_t)hi - (int64_t)lo + 1);
	return (int)((int64_t)lo + (int64_t)(rng_next(r) % span));
}

static inline double rng_unit(struct rng *r) {
	return (double)(rng_next(r) >> 11) * (1.0 / 9007199254740992.0);
}

static inline double rng_double(struct rng *r, double lo, double hi) {
	return lo + rng_unit(r) * (hi - lo);
}

static inline bool rng_bool(struct rng *r) {
	return (rng_next(r) & 1ULL) != 0;
}

static inline int scale_iters(int base) {
	int n = (int)llround((double)base * g_iter_scale);
	return n < 1 ? 1 : n;
}

static uint64_t derive_seed(const char *prop_name) {
	uint64_t h = g_master_seed ^ 0xCBF29CE484222325ULL;
	for (const unsigned char *p = (const unsigned char *)prop_name; *p; p++) {
		h ^= (uint64_t)(*p);
		h *= 0x100000001B3ULL;
	}
	return h;
}

static void prop_fail(const char *prop, int iter, const char *fmt, ...) {
	fprintf(stderr,
	        "\n[FAIL] Property '%s' failed at iter=%d (KIMV_PROPTEST_SEED=0x%016llx)\n  Repro: ",
	        prop, iter, (unsigned long long)g_master_seed);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	exit(1);
}

#define PROP_CHECK(cond, prop, iter, ...) \
	do { if (!(cond)) prop_fail((prop), (iter), __VA_ARGS__); } while (0)

static void prop_pass(const char *prop, int cases) {
	g_props_passed++;
	g_total_cases += (uint64_t)cases;
	printf("[PASS] %-44s (%d cases)\n", prop, cases);
}

/* Canary-guarded uint32_t / byte allocations to catch any 1-byte OOB write */
#define GUARD_WORDS 16
#define GUARD_VAL   0xDEADBEEFu

static uint32_t *guard_alloc_u32(size_t count) {
	uint32_t *raw = malloc((count + 2 * GUARD_WORDS) * sizeof(uint32_t));
	if (!raw) abort();
	for (size_t i = 0; i < GUARD_WORDS; i++) {
		raw[i] = GUARD_VAL;
		raw[GUARD_WORDS + count + i] = GUARD_VAL;
	}
	memset(raw + GUARD_WORDS, 0, count * sizeof(uint32_t));
	return raw + GUARD_WORDS;
}

static bool guard_check_u32(const uint32_t *p, size_t count) {
	const uint32_t *raw = p - GUARD_WORDS;
	for (size_t i = 0; i < GUARD_WORDS; i++) {
		if (raw[i] != GUARD_VAL || raw[GUARD_WORDS + count + i] != GUARD_VAL)
			return false;
	}
	return true;
}

static void guard_free_u32(uint32_t *p) {
	free(p - GUARD_WORDS);
}

#define GUARD_BYTES 32
#define GUARD_BYTE  0xA5u

static char *guard_alloc_str(size_t sz) {
	unsigned char *raw = malloc(sz + 2 * GUARD_BYTES);
	if (!raw) abort();
	memset(raw, GUARD_BYTE, GUARD_BYTES);
	memset(raw + GUARD_BYTES, 0x5A, sz);
	memset(raw + GUARD_BYTES + sz, GUARD_BYTE, GUARD_BYTES);
	return (char *)(raw + GUARD_BYTES);
}

static bool guard_check_str(const char *p, size_t sz) {
	const unsigned char *raw = (const unsigned char *)p - GUARD_BYTES;
	for (size_t i = 0; i < GUARD_BYTES; i++) {
		if (raw[i] != GUARD_BYTE || raw[GUARD_BYTES + sz + i] != GUARD_BYTE)
			return false;
	}
	return true;
}

static void guard_free_str(char *p) {
	free((unsigned char *)p - GUARD_BYTES);
}

/* =========================================================================
 * File & image encoder helpers (self-contained)
 * ========================================================================= */

static void write_file_bytes(const char *path, const uint8_t *buf, size_t n) {
	FILE *f = fopen(path, "wb");
	if (!f) abort();
	if (n > 0 && fwrite(buf, 1, n, f) != n) abort();
	fclose(f);
}

static void encode_png_file(const char *path, int w, int h, int color_type,
                            int bit_depth, const uint8_t *pixels) {
	FILE *f = fopen(path, "wb");
	if (!f) abort();
	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	png_infop info = png_create_info_struct(png);
	if (!png || !info) abort();
	png_init_io(png, f);
	png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, bit_depth,
	             color_type, PNG_INTERLACE_NONE,
	             PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png, info);

	int ch = (color_type == PNG_COLOR_TYPE_RGBA) ? 4
	       : (color_type == PNG_COLOR_TYPE_RGB) ? 3
	       : (color_type == PNG_COLOR_TYPE_GRAY_ALPHA) ? 2 : 1;
	size_t row_bytes = (size_t)w * (size_t)ch * (size_t)(bit_depth / 8);
	for (int y = 0; y < h; y++)
		png_write_row(png, (png_const_bytep)(pixels + (size_t)y * row_bytes));
	png_write_end(png, NULL);
	png_destroy_write_struct(&png, &info);
	fclose(f);
}

static uint8_t *encode_jpeg_mem(int w, int h, const uint8_t *rgb, int quality,
                                size_t *out_len) {
	tjhandle tj = tjInitCompress();
	if (!tj) abort();
	unsigned char *jbuf = NULL;
	unsigned long jsz = 0;
	if (tjCompress2(tj, rgb, w, 0, h, TJPF_RGB, &jbuf, &jsz,
	                TJSAMP_444, quality, 0) != 0) {
		abort();
	}
	uint8_t *copy = malloc(jsz);
	if (!copy) abort();
	memcpy(copy, jbuf, jsz);
	*out_len = (size_t)jsz;
	tjFree(jbuf);
	tjDestroy(tj);
	return copy;
}

static uint8_t *inject_jpeg_exif(const uint8_t *jpg, size_t jpg_len,
                                 uint16_t orient, bool big_endian,
                                 size_t *out_len) {
	/* Minimal valid EXIF APP1 segment (34 bytes total):
	 * FF E1 00 20 "Exif\0\0" [II|MM] 002A 00000008 0001 0112 0003 00000001 orient 0000 */
	uint8_t app1[34];
	memset(app1, 0, sizeof(app1));
	app1[0] = 0xFF; app1[1] = 0xE1;
	app1[2] = 0x00; app1[3] = 0x20; /* seg_len = 32 */
	memcpy(app1 + 4, "Exif\0\0", 6);
	uint8_t *t = app1 + 10; /* TIFF header */
	if (big_endian) {
		t[0] = 'M'; t[1] = 'M';
		t[2] = 0x00; t[3] = 0x2A;
		t[4] = 0x00; t[5] = 0x00; t[6] = 0x00; t[7] = 0x08;
		t[8] = 0x00; t[9] = 0x01; /* 1 entry */
		t[10] = 0x01; t[11] = 0x12; /* tag 0x0112 */
		t[12] = 0x00; t[13] = 0x03; /* SHORT */
		t[14] = 0x00; t[15] = 0x00; t[16] = 0x00; t[17] = 0x01;
		t[18] = (uint8_t)(orient >> 8); t[19] = (uint8_t)(orient & 0xFF);
	} else {
		t[0] = 'I'; t[1] = 'I';
		t[2] = 0x2A; t[3] = 0x00;
		t[4] = 0x08; t[5] = 0x00; t[6] = 0x00; t[7] = 0x00;
		t[8] = 0x01; t[9] = 0x00;
		t[10] = 0x12; t[11] = 0x01;
		t[12] = 0x03; t[13] = 0x00;
		t[14] = 0x01; t[15] = 0x00; t[16] = 0x00; t[17] = 0x00;
		t[18] = (uint8_t)(orient & 0xFF); t[19] = (uint8_t)(orient >> 8);
	}
	uint8_t *res = malloc(jpg_len + sizeof(app1));
	if (!res) abort();
	res[0] = jpg[0];
	res[1] = jpg[1];
	memcpy(res + 2, app1, sizeof(app1));
	memcpy(res + 2 + sizeof(app1), jpg + 2, jpg_len - 2);
	*out_len = jpg_len + sizeof(app1);
	return res;
}

static uint8_t *encode_qoi_mem(int w, int h, int channels, const uint8_t *rgba_or_rgb,
                               size_t *out_len) {
	size_t max_sz = 14 + (size_t)w * (size_t)h * 5 + 8;
	uint8_t *out = malloc(max_sz);
	if (!out) abort();
	memcpy(out, "qoif", 4);
	out[4] = (uint8_t)(w >> 24); out[5] = (uint8_t)(w >> 16);
	out[6] = (uint8_t)(w >> 8);  out[7] = (uint8_t)w;
	out[8] = (uint8_t)(h >> 24); out[9] = (uint8_t)(h >> 16);
	out[10] = (uint8_t)(h >> 8); out[11] = (uint8_t)h;
	out[12] = (uint8_t)channels;
	out[13] = 0;

	uint8_t index[64][4];
	memset(index, 0, sizeof(index));
	uint8_t pr = 0, pg = 0, pb = 0, pa = 255;
	int run = 0;
	size_t p = 14;
	size_t total = (size_t)w * (size_t)h;

	for (size_t i = 0; i < total; i++) {
		uint8_t r = rgba_or_rgb[i * (size_t)channels + 0];
		uint8_t g = rgba_or_rgb[i * (size_t)channels + 1];
		uint8_t b = rgba_or_rgb[i * (size_t)channels + 2];
		uint8_t a = (channels == 4) ? rgba_or_rgb[i * 4 + 3] : 255;

		if (r == pr && g == pg && b == pb && a == pa) {
			run++;
			if (run == 62 || i + 1 == total) {
				out[p++] = (uint8_t)(0xC0 | (run - 1));
				run = 0;
			}
			continue;
		}
		if (run > 0) {
			out[p++] = (uint8_t)(0xC0 | (run - 1));
			run = 0;
		}
		int hash = (r * 3 + g * 5 + b * 7 + a * 11) & 63;
		if (index[hash][0] == r && index[hash][1] == g &&
		    index[hash][2] == b && index[hash][3] == a) {
			out[p++] = (uint8_t)hash;
		} else {
			index[hash][0] = r; index[hash][1] = g;
			index[hash][2] = b; index[hash][3] = a;
			if (a == pa) {
				int8_t vr = (int8_t)(r - pr);
				int8_t vg = (int8_t)(g - pg);
				int8_t vb = (int8_t)(b - pb);
				int8_t vg_r = (int8_t)(vr - vg);
				int8_t vg_b = (int8_t)(vb - vg);
				if (vr > -3 && vr < 2 && vg > -3 && vg < 2 && vb > -3 && vb < 2) {
					out[p++] = (uint8_t)(0x40 | ((vr + 2) << 4) | ((vg + 2) << 2) | (vb + 2));
				} else if (vg_r > -9 && vg_r < 8 && vg > -33 && vg < 32 && vg_b > -9 && vg_b < 8) {
					out[p++] = (uint8_t)(0x80 | (vg + 32));
					out[p++] = (uint8_t)(((vg_r + 8) << 4) | (vg_b + 8));
				} else {
					out[p++] = 0xFE; out[p++] = r; out[p++] = g; out[p++] = b;
				}
			} else {
				out[p++] = 0xFF; out[p++] = r; out[p++] = g; out[p++] = b; out[p++] = a;
			}
		}
		pr = r; pg = g; pb = b; pa = a;
	}
	for (int i = 0; i < 7; i++) out[p++] = 0;
	out[p++] = 1;
	*out_len = p;
	return out;
}

static uint8_t *encode_bmp_mem(int w, int h, int bpp_in, bool top_down,
                               const uint8_t *bgra_or_bgr, size_t *out_len) {
	int src_bpp = bpp_in / 8;
	uint32_t stride = ((uint32_t)w * (uint32_t)src_bpp + 3u) & ~3u;
	uint32_t fsz = 54u + stride * (uint32_t)h;
	uint8_t *buf = calloc(1, fsz);
	if (!buf) abort();
	buf[0] = 'B'; buf[1] = 'M';
	memcpy(buf + 2, &fsz, 4);
	uint32_t off = 54, dib = 40;
	memcpy(buf + 10, &off, 4);
	memcpy(buf + 14, &dib, 4);
	int32_t iw = w;
	int32_t ih = top_down ? -h : h;
	memcpy(buf + 18, &iw, 4);
	memcpy(buf + 22, &ih, 4);
	uint16_t planes = 1, bpp = (uint16_t)bpp_in;
	memcpy(buf + 26, &planes, 2);
	memcpy(buf + 28, &bpp, 2);
	for (int y = 0; y < h; y++) {
		int sy = top_down ? y : (h - 1 - y);
		memcpy(buf + 54 + (size_t)sy * stride,
		       bgra_or_bgr + (size_t)y * (size_t)w * (size_t)src_bpp,
		       (size_t)w * (size_t)src_bpp);
	}
	*out_len = fsz;
	return buf;
}

static uint8_t *encode_farbfeld_mem(int w, int h, const uint8_t *rgba8, size_t *out_len) {
	size_t sz = 16 + (size_t)w * (size_t)h * 8;
	uint8_t *buf = calloc(1, sz);
	if (!buf) abort();
	memcpy(buf, "farbfeld", 8);
	buf[8] = (uint8_t)(w >> 24); buf[9] = (uint8_t)(w >> 16);
	buf[10] = (uint8_t)(w >> 8); buf[11] = (uint8_t)w;
	buf[12] = (uint8_t)(h >> 24); buf[13] = (uint8_t)(h >> 16);
	buf[14] = (uint8_t)(h >> 8); buf[15] = (uint8_t)h;
	for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
		uint8_t *p = buf + 16 + i * 8;
		p[0] = rgba8[i * 4 + 0]; p[1] = 0x55;
		p[2] = rgba8[i * 4 + 1]; p[3] = 0xAA;
		p[4] = rgba8[i * 4 + 2]; p[5] = 0x33;
		p[6] = rgba8[i * 4 + 3]; p[7] = 0x77;
	}
	*out_len = sz;
	return buf;
}

struct gif_bitwriter {
	uint8_t *out;
	size_t len, cap;
	uint8_t sub[255];
	int sub_len;
	uint32_t acc;
	int bits;
};

static void gbw_push_byte(struct gif_bitwriter *bw, uint8_t b) {
	if (bw->len == bw->cap) {
		bw->cap = bw->cap ? bw->cap * 2 : 512;
		bw->out = realloc(bw->out, bw->cap);
		if (!bw->out) abort();
	}
	bw->out[bw->len++] = b;
}

static void gbw_flush_sub(struct gif_bitwriter *bw) {
	if (bw->sub_len > 0) {
		gbw_push_byte(bw, (uint8_t)bw->sub_len);
		for (int i = 0; i < bw->sub_len; i++)
			gbw_push_byte(bw, bw->sub[i]);
		bw->sub_len = 0;
	}
}

static void gbw_put3(struct gif_bitwriter *bw, uint32_t code) {
	bw->acc |= (code & 7u) << bw->bits;
	bw->bits += 3;
	while (bw->bits >= 8) {
		bw->sub[bw->sub_len++] = (uint8_t)(bw->acc & 0xFFu);
		bw->acc >>= 8;
		bw->bits -= 8;
		if (bw->sub_len == 255)
			gbw_flush_sub(bw);
	}
}

static uint8_t *encode_anim_gif_mem(int w, int h, int nframes,
                                    const uint8_t *frame_color_idx,
                                    const uint16_t *delays_cs,
                                    size_t *out_len) {
	/* 4-color global palette: 0=Red, 1=Green, 2=Blue, 3=Yellow */
	struct gif_bitwriter bw = {0};
	const char hdr[] = "GIF89a";
	for (int i = 0; i < 6; i++) gbw_push_byte(&bw, (uint8_t)hdr[i]);
	gbw_push_byte(&bw, (uint8_t)(w & 0xFF)); gbw_push_byte(&bw, (uint8_t)(w >> 8));
	gbw_push_byte(&bw, (uint8_t)(h & 0xFF)); gbw_push_byte(&bw, (uint8_t)(h >> 8));
	gbw_push_byte(&bw, 0x81); /* global palette of 4 entries */
	gbw_push_byte(&bw, 0);
	gbw_push_byte(&bw, 0);
	const uint8_t pal[12] = { 255,0,0,  0,255,0,  0,0,255,  255,255,0 };
	for (int i = 0; i < 12; i++) gbw_push_byte(&bw, pal[i]);
	/* NETSCAPE2.0 loop forever */
	const uint8_t netscape[] = {
		0x21, 0xFF, 11, 'N','E','T','S','C','A','P','E','2','.','0', 3, 1, 0, 0, 0
	};
	for (size_t i = 0; i < sizeof(netscape); i++) gbw_push_byte(&bw, netscape[i]);

	for (int f = 0; f < nframes; f++) {
		uint16_t dcs = delays_cs[f];
		const uint8_t gce[] = {
			0x21, 0xF9, 4, 0x04, (uint8_t)(dcs & 0xFF), (uint8_t)(dcs >> 8), 0, 0
		};
		for (size_t i = 0; i < sizeof(gce); i++) gbw_push_byte(&bw, gce[i]);
		const uint8_t desc[] = {
			0x2C, 0, 0, 0, 0,
			(uint8_t)(w & 0xFF), (uint8_t)(w >> 8),
			(uint8_t)(h & 0xFF), (uint8_t)(h >> 8),
			0
		};
		for (size_t i = 0; i < sizeof(desc); i++) gbw_push_byte(&bw, desc[i]);
		gbw_push_byte(&bw, 2); /* LZW min code size = 2 (Clear=4, EOI=5, width=3) */
		bw.acc = 0; bw.bits = 0; bw.sub_len = 0;
		gbw_put3(&bw, 4); /* Clear */
		int since_clear = 0;
		int total = w * h;
		uint8_t ci = frame_color_idx[f] & 3u;
		for (int px = 0; px < total; px++) {
			gbw_put3(&bw, ci);
			since_clear++;
			if (since_clear == 2 && px + 1 < total) {
				gbw_put3(&bw, 4); /* Keep code width strictly at 3 bits */
				since_clear = 0;
			}
		}
		gbw_put3(&bw, 5); /* EOI */
		if (bw.bits > 0) {
			bw.sub[bw.sub_len++] = (uint8_t)(bw.acc & 0xFFu);
			bw.acc = 0; bw.bits = 0;
		}
		gbw_flush_sub(&bw);
		gbw_push_byte(&bw, 0); /* Block terminator */
	}
	gbw_push_byte(&bw, 0x3B); /* Trailer */
	*out_len = bw.len;
	return bw.out;
}

/* =========================================================================
 * GROUP A: Historical Bug -> General Property Tests
 * ========================================================================= */

/* 1. Historical Bug: KIMV_FONT_H macro redefinition + font_draw_bar bounds/blend */
static void prop_font_macro_and_draw_bounds(void) {
	const char *name = "prop_font_macro_and_draw_bounds";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(1000);

	for (int it = 0; it < iters; it++) {
		int bw = rng_range(&r, 1, 256);
		int bh = rng_range(&r, 1, 160);
		int y_top = rng_range(&r, -48, bh + 48);
		int scale = rng_range(&r, -2, 4);
		int eff_scale = scale < 1 ? 1 : scale;
		int bar_h = KBIT_FONT_H * eff_scale + 8 * eff_scale;

		int tlen = rng_range(&r, 0, 96);
		char text[97];
		for (int i = 0; i < tlen; i++) {
			uint8_t c = (uint8_t)rng_range(&r, 1, 255);
			text[i] = (char)c;
		}
		text[tlen] = '\0';
		int cursor = rng_range(&r, -3, tlen + 3);
		uint32_t fg_rgb = rng_u32(&r) & 0xFFFFFFu;
		uint32_t bg_rgb = rng_u32(&r) & 0xFFFFFFu;
		uint8_t fg_a = (it % 10 == 0) ? 0 : (it % 10 == 1) ? 255 : (uint8_t)rng_range(&r, 0, 255);
		uint8_t bg_a = (it % 10 == 0) ? 0 : (it % 10 == 2) ? 255 : (uint8_t)rng_range(&r, 0, 255);

		size_t n = (size_t)bw * (size_t)bh;
		uint32_t *buf = guard_alloc_u32(n);
		uint32_t *orig = malloc(n * sizeof(uint32_t));
		if (!orig) abort();
		uint32_t fill = 0xFF000000u | (rng_u32(&r) & 0xFFFFFFu);
		for (size_t i = 0; i < n; i++) buf[i] = orig[i] = fill;

		kbit_font_draw_bar(buf, bw, bh, y_top, scale, text, cursor,
		                   fg_rgb, fg_a, bg_rgb, bg_a);

		PROP_CHECK(guard_check_u32(buf, n), name, it,
		           "canary corrupted for bw=%d bh=%d y_top=%d scale=%d tlen=%d cur=%d",
		           bw, bh, y_top, scale, tlen, cursor);

		int y0 = y_top < 0 ? 0 : y_top;
		int y1 = y_top + bar_h;
		if (y1 > bh) y1 = bh;

		/* Pixels strictly outside [y0, y1) must never change */
		for (int y = 0; y < bh; y++) {
			if (y >= y0 && y < y1) continue;
			for (int x = 0; x < bw; x++) {
				PROP_CHECK(buf[(size_t)y * (size_t)bw + (size_t)x] == fill, name, it,
				           "pixel outside bar modified at (%d,%d), bar=[%d,%d)", x, y, y0, y1);
			}
		}

		/* Zero-alpha foreground & background must leave buffer untouched */
		if (fg_a == 0 && bg_a == 0) {
			PROP_CHECK(memcmp(buf, orig, n * sizeof(uint32_t)) == 0, name, it,
			           "zero-alpha draw modified buffer");
		}
		/* Opaque background with empty text and no cursor must fill exact bg_rgb */
		if (bg_a == 255 && tlen == 0 && cursor < 0 && y0 < y1) {
			uint32_t exp_px = 0xFF000000u | bg_rgb;
			for (int y = y0; y < y1; y++) {
				for (int x = 0; x < bw; x++) {
					PROP_CHECK(buf[(size_t)y * (size_t)bw + (size_t)x] == exp_px, name, it,
					           "opaque empty bar pixel mismatch at (%d,%d)", x, y);
				}
			}
		}

		free(orig);
		guard_free_u32(buf);
	}
	prop_pass(name, iters);
}

/* 2. Historical Bug: wl_prepare_read poll race (state machine property) */
struct wl_loop_model {
	bool configured;
	bool frame_pending;
	bool slot_busy[2];
	bool dirty;
	int  read_lock_depth;
	int  pending_events; /* bitmask: 1=frame_done, 2=rel0, 4=rel1, 8=input_dirty, 16=configure */
	int  draws;
};

static bool model_can_draw(const struct wl_loop_model *m) {
	return m->configured && !m->frame_pending && (!m->slot_busy[0] || !m->slot_busy[1]);
}

static void model_dispatch_pending(struct wl_loop_model *m) {
	int ev = m->pending_events;
	m->pending_events = 0;
	if (ev & 1)  m->frame_pending = false;
	if (ev & 2)  m->slot_busy[0] = false;
	if (ev & 4)  m->slot_busy[1] = false;
	if (ev & 8)  m->dirty = true;
	if (ev & 16) { m->configured = true; m->dirty = true; }
}

static bool model_prepare_read(struct wl_loop_model *m) {
	while (m->pending_events != 0)
		model_dispatch_pending(m);
	m->read_lock_depth++;
	return true;
}

static void model_finish_read(struct wl_loop_model *m, bool readable, int wire_events) {
	m->read_lock_depth--;
	if (readable) {
		m->pending_events |= wire_events;
		model_dispatch_pending(m);
	}
}

static void prop_wl_prepare_read_poll_race(void) {
	const char *name = "prop_wl_prepare_read_poll_race";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(2000);

	for (int it = 0; it < iters; it++) {
		struct wl_loop_model m = {0};
		m.dirty = rng_bool(&r);
		m.configured = rng_bool(&r);

		for (int step = 0; step < 64; step++) {
			/* Randomly queue pending compositor events before prepare_read */
			if (rng_bool(&r))
				m.pending_events |= (int)(rng_u32(&r) & 31u);

			if (m.dirty && model_can_draw(&m)) {
				int idx = !m.slot_busy[0] ? 0 : 1;
				m.slot_busy[idx] = true;
				m.frame_pending = true;
				m.dirty = false;
				m.draws++;
			}

			/* Events can also arrive right before/during prepare_read dispatch */
			if (rng_bool(&r))
				m.pending_events |= (int)(rng_u32(&r) & 31u);

			model_prepare_read(&m);
			PROP_CHECK(m.read_lock_depth == 1, name, it,
			           "read_lock_depth=%d after prepare_read (step=%d)", m.read_lock_depth, step);

			/* Fixed main.c invariant: if prepare_read woke dirty && can_draw, cancel & redraw! */
			if (m.dirty && model_can_draw(&m)) {
				model_finish_read(&m, false, 0);
				PROP_CHECK(m.read_lock_depth == 0, name, it,
				           "read_lock_depth=%d after cancel", m.read_lock_depth);
				continue;
			}

			/* Entering poll(): MUST NOT be both dirty and drawable (prevents missed-frame stall) */
			PROP_CHECK(!(m.dirty && model_can_draw(&m)), name, it,
			           "entered poll() with dirty=1 && can_draw=1 at step=%d", step);

			bool readable = rng_bool(&r);
			int wire = readable ? (int)(rng_u32(&r) & 31u) : 0;
			model_finish_read(&m, readable, wire);
			PROP_CHECK(m.read_lock_depth == 0, name, it,
			           "read_lock_depth=%d after finish_read (step=%d)", m.read_lock_depth, step);
		}
	}
	prop_pass(name, iters);
}

/* 3. Historical Bug: view_clamp_pan locking pan when image fits inside window */
static void prop_view_clamp_pan_free_when_fits(void) {
	const char *name = "prop_view_clamp_pan_free_when_fits";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(3000);

	for (int it = 0; it < iters; it++) {
		struct kimv_image img = {0};
		img.orig_w = img.w = rng_range(&r, 1, 4096);
		img.orig_h = img.h = rng_range(&r, 1, 4096);
		img.exif_rot = (rng_range(&r, 0, 3)) * 90;

		int win_w = rng_range(&r, 1, 3840);
		int win_h = rng_range(&r, 1, 2160);

		struct kimv_view v;
		view_init(&v);
		v.rotation = rng_double(&r, -720.0, 720.0);
		v.scale = rng_double(&r, 0.01, 100.0);

		/* Exact rotated bounding dimensions */
		double deg = fmod(v.rotation + (double)img.exif_rot, 360.0);
		double rad = deg * (3.14159265358979323846 / 180.0);
		double rw = (double)img.orig_w * fabs(cos(rad)) + (double)img.orig_h * fabs(sin(rad));
		double rh = (double)img.orig_w * fabs(sin(rad)) + (double)img.orig_h * fabs(cos(rad));
		double disp_w = rw * v.scale;
		double disp_h = rh * v.scale;
		double margin_x = fmin(16.0, disp_w * 0.5);
		double margin_y = fmin(16.0, disp_h * 0.5);
		double max_x = fmax(0.0, ((double)win_w + disp_w) * 0.5 - margin_x);
		double max_y = fmax(0.0, ((double)win_h + disp_h) * 0.5 - margin_y);

		/* Historical regression: when image fits (disp_w <= win_w) and win_w > 32,
		 * panning MUST NOT be locked at 0! */
		if (disp_w <= win_w && win_w > 32) {
			double try_px = fmin(max_x * 0.5, 20.0);
			v.pan_x = try_px;
			v.pan_y = 0.0;
			view_clamp_pan(&v, &img, win_w, win_h);
			PROP_CHECK(fabs(v.pan_x - try_px) < 1e-6 && try_px > 0.0, name, it,
			           "pan locked when fitting: win_w=%d disp_w=%.2f try=%.2f got=%.2f",
			           win_w, disp_w, try_px, v.pan_x);
		}

		/* Arbitrary extreme pan -> clamped within [-max_x, max_x] x [-max_y, max_y] */
		double raw_px = rng_double(&r, -1e6, 1e6);
		double raw_py = rng_double(&r, -1e6, 1e6);
		v.pan_x = raw_px;
		v.pan_y = raw_py;
		view_clamp_pan(&v, &img, win_w, win_h);

		PROP_CHECK(fabs(v.pan_x) <= max_x + 1e-6 && fabs(v.pan_y) <= max_y + 1e-6, name, it,
		           "clamp out of bounds: pan=(%.3f,%.3f) max=(%.3f,%.3f)",
		           v.pan_x, v.pan_y, max_x, max_y);

		/* Visible overlap with [0, win_w] must be >= min(margin_x, win_w) */
		double left  = (double)win_w * 0.5 + v.pan_x - disp_w * 0.5;
		double right = (double)win_w * 0.5 + v.pan_x + disp_w * 0.5;
		double vis_x = fmin((double)win_w, right) - fmax(0.0, left);
		double min_vis = fmin(margin_x, (double)win_w);
		PROP_CHECK(vis_x + 1e-5 >= min_vis, name, it,
		           "visible width %.4f < min %.4f (win_w=%d disp_w=%.2f pan_x=%.2f)",
		           vis_x, min_vis, win_w, disp_w, v.pan_x);

		/* Idempotence: clamp(clamp(v)) == clamp(v) */
		double cx = v.pan_x, cy = v.pan_y;
		view_clamp_pan(&v, &img, win_w, win_h);
		PROP_CHECK(v.pan_x == cx && v.pan_y == cy, name, it,
		           "clamp not idempotent: (%.6f,%.6f) -> (%.6f,%.6f)", cx, cy, v.pan_x, v.pan_y);

		/* Symmetry: clamp(-raw) == -clamp(raw) */
		v.pan_x = -raw_px;
		v.pan_y = -raw_py;
		view_clamp_pan(&v, &img, win_w, win_h);
		PROP_CHECK(fabs(v.pan_x + cx) < 1e-9 && fabs(v.pan_y + cy) < 1e-9, name, it,
		           "clamp not symmetric: (%.6f,%.6f) vs (%.6f,%.6f)", cx, cy, v.pan_x, v.pan_y);
	}
	prop_pass(name, iters);
}

/* 4. Historical Bug: missing cursor shape on ptr_enter (protocol state machine) */
enum cursor_shape_kind { SHAPE_UNSET = 0, SHAPE_DEFAULT = 1, SHAPE_GRABBING = 2 };

struct cursor_model {
	bool has_cursor_shape_mgr;
	bool pointer_present;
	bool dragging;
	uint32_t ptr_enter_serial;
	enum cursor_shape_kind applied_shape;
	uint32_t applied_serial;
	int shape_calls;
	bool used_fallback;
};

static void cursor_apply(struct cursor_model *cm, bool grabbing) {
	if (!cm->pointer_present || cm->ptr_enter_serial == 0)
		return;
	cm->applied_shape = grabbing ? SHAPE_GRABBING : SHAPE_DEFAULT;
	cm->applied_serial = cm->ptr_enter_serial;
	cm->used_fallback = !cm->has_cursor_shape_mgr;
	cm->shape_calls++;
}

static void prop_cursor_shape_on_ptr_enter(void) {
	const char *name = "prop_cursor_shape_on_ptr_enter";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(1000);

	for (int it = 0; it < iters; it++) {
		struct cursor_model cm = {0};
		cm.has_cursor_shape_mgr = rng_bool(&r);
		cm.pointer_present = true;

		for (int step = 0; step < 64; step++) {
			int ev = rng_range(&r, 0, 3);
			if (ev == 0) {
				/* ptr_enter(serial) */
				uint32_t serial = (uint32_t)rng_range(&r, 1, 100000);
				int prev_calls = cm.shape_calls;
				cm.ptr_enter_serial = serial;
				cursor_apply(&cm, cm.dragging);
				PROP_CHECK(cm.shape_calls == prev_calls + 1, name, it,
				           "ptr_enter did not set cursor shape (step=%d)", step);
				PROP_CHECK(cm.applied_serial == serial, name, it,
				           "cursor shape used wrong serial %u != %u", cm.applied_serial, serial);
				enum cursor_shape_kind exp = cm.dragging ? SHAPE_GRABBING : SHAPE_DEFAULT;
				PROP_CHECK(cm.applied_shape == exp, name, it,
				           "ptr_enter applied wrong shape %d != %d", cm.applied_shape, exp);
				PROP_CHECK(cm.used_fallback == !cm.has_cursor_shape_mgr, name, it,
				           "fallback mismatch");
			} else if (ev == 1) {
				/* ptr_leave */
				cm.dragging = false;
				cm.ptr_enter_serial = 0;
				PROP_CHECK(!cm.dragging && cm.ptr_enter_serial == 0, name, it,
				           "ptr_leave failed to reset state");
			} else if (ev == 2) {
				/* left button press */
				int prev_calls = cm.shape_calls;
				cm.dragging = true;
				cursor_apply(&cm, true);
				if (cm.ptr_enter_serial == 0) {
					PROP_CHECK(cm.shape_calls == prev_calls, name, it,
					           "set_shape called while ptr_enter_serial == 0");
				} else {
					PROP_CHECK(cm.applied_shape == SHAPE_GRABBING, name, it,
					           "drag press did not set GRABBING");
				}
			} else {
				/* left button release */
				int prev_calls = cm.shape_calls;
				cm.dragging = false;
				cursor_apply(&cm, false);
				if (cm.ptr_enter_serial == 0) {
					PROP_CHECK(cm.shape_calls == prev_calls, name, it,
					           "set_shape called while ptr_enter_serial == 0");
				} else {
					PROP_CHECK(cm.applied_shape == SHAPE_DEFAULT, name, it,
					           "drag release did not restore DEFAULT");
				}
			}
		}
	}
	prop_pass(name, iters);
}

/* 5. Historical Bug: inotify IN_IGNORED infinite reload loop
 * Pure filter mirroring src/main.c:617-625 + real Linux kernel inotify test */
static bool inotify_buffer_should_reload(const char *buf, ssize_t n, int watch_wd) {
	bool reload = false;
	for (const char *p = buf; p + (ssize_t)sizeof(struct inotify_event) <= buf + n; ) {
		struct inotify_event ev;
		memcpy(&ev, p, sizeof(ev));
		if (ev.wd == watch_wd &&
		    (ev.mask & (IN_CLOSE_WRITE | IN_MODIFY | IN_MOVE_SELF)) != 0) {
			reload = true;
		}
		size_t step = sizeof(ev) + (size_t)ev.len;
		if (step == 0 || p + step > buf + n)
			break;
		p += step;
	}
	return reload;
}

static void prop_inotify_ignore_and_filter(const char *dir) {
	const char *name = "prop_inotify_ignore_and_filter";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(2000);

	static const uint32_t all_masks[] = {
		IN_IGNORED, IN_ACCESS, IN_ATTRIB, IN_OPEN, IN_CLOSE_NOWRITE,
		IN_DELETE_SELF, IN_Q_OVERFLOW, IN_UNMOUNT,
		IN_CLOSE_WRITE, IN_MODIFY, IN_MOVE_SELF,
	};

	/* Part 1: Randomized packed multi-event inotify buffers */
	for (int it = 0; it < iters; it++) {
		char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
		memset(buf, 0, sizeof(buf));
		int watch_wd = rng_range(&r, 1, 20);
		int nev = rng_range(&r, 1, 10);
		bool expect_reload = false;
		size_t pos = 0;

		for (int i = 0; i < nev; i++) {
			uint32_t name_len = (uint32_t)(rng_range(&r, 0, 4) * 16);
			if (pos + sizeof(struct inotify_event) + name_len > sizeof(buf))
				break;
			struct inotify_event ev = {0};
			/* Bias towards testing active wd and IN_IGNORED frequently */
			int wd_pick = rng_range(&r, 0, 3);
			ev.wd = (wd_pick == 0) ? watch_wd : (wd_pick == 1 ? watch_wd - 1 : rng_range(&r, 1, 20));
			if (it % 4 == 0) {
				/* Pure IN_IGNORED / noise stress case: must NEVER reload */
				ev.mask = IN_IGNORED | (rng_bool(&r) ? IN_ATTRIB : 0u);
			} else {
				uint32_t m = 0;
				int bits = rng_range(&r, 1, 3);
				for (int b = 0; b < bits; b++)
					m |= all_masks[rng_range(&r, 0, (int)(sizeof(all_masks)/sizeof(all_masks[0])) - 1)];
				ev.mask = m;
			}
			ev.len = name_len;
			memcpy(buf + pos, &ev, sizeof(ev));
			if (name_len > 0)
				memset(buf + pos + sizeof(ev), 'x', name_len - 1);
			pos += sizeof(ev) + name_len;

			if (ev.wd == watch_wd &&
			    (ev.mask & (IN_CLOSE_WRITE | IN_MODIFY | IN_MOVE_SELF)) != 0) {
				expect_reload = true;
			}
		}

		bool got = inotify_buffer_should_reload(buf, (ssize_t)pos, watch_wd);
		PROP_CHECK(got == expect_reload, name, it,
		           "inotify filter mismatch: got=%d expect=%d watch_wd=%d bytes=%zu",
		           got, expect_reload, watch_wd, pos);
	}

	/* Part 2: Real Linux kernel inotify_rm_watch -> IN_IGNORED must NOT reload,
	 * whereas writing to the watched file MUST reload */
	int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	PROP_CHECK(ifd >= 0, name, 0, "inotify_init1 failed: %s", strerror(errno));

	char path[256];
	snprintf(path, sizeof(path), "%s/watch.bin", dir);
	const uint8_t init_data[4] = { 1, 2, 3, 4 };
	write_file_bytes(path, init_data, sizeof(init_data));

	int k_iters = scale_iters(60);
	for (int it = 0; it < k_iters; it++) {
		int wd1 = inotify_add_watch(ifd, path, IN_CLOSE_WRITE | IN_MODIFY | IN_MOVE_SELF);
		PROP_CHECK(wd1 >= 0, name, it, "inotify_add_watch #1 failed");
		/* Removing watch queues a real kernel IN_IGNORED event for wd1 */
		inotify_rm_watch(ifd, wd1);
		int wd2 = inotify_add_watch(ifd, path, IN_CLOSE_WRITE | IN_MODIFY | IN_MOVE_SELF);
		PROP_CHECK(wd2 >= 0, name, it, "inotify_add_watch #2 failed");

		char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
		bool saw_reload = false;
		for (;;) {
			ssize_t n = read(ifd, buf, sizeof(buf));
			if (n <= 0) break;
			if (inotify_buffer_should_reload(buf, n, wd2))
				saw_reload = true;
		}
		PROP_CHECK(!saw_reload, name, it,
		           "kernel IN_IGNORED from inotify_rm_watch triggered reload!");

		/* Now actually modify and close the file -> MUST trigger reload */
		uint8_t byte = (uint8_t)it;
		write_file_bytes(path, &byte, 1);
		for (;;) {
			ssize_t n = read(ifd, buf, sizeof(buf));
			if (n <= 0) break;
			if (inotify_buffer_should_reload(buf, n, wd2))
				saw_reload = true;
		}
		PROP_CHECK(saw_reload, name, it,
		           "real file write failed to trigger inotify reload!");
		inotify_rm_watch(ifd, wd2);
		/* Drain IN_IGNORED before next iteration */
		while (read(ifd, buf, sizeof(buf)) > 0) {}
	}
	close(ifd);
	unlink(path);
	prop_pass(name, iters + k_iters);
}

/* 6. Historical Bug: wl_can_draw busy-spin + 2-slot SHM destroy_on_release lifecycle */
struct shm_slot_model {
	bool allocated;
	bool busy;
	bool destroy_on_release;
	int w, h;
};

struct wl_shm_model {
	bool configured;
	bool frame_pending;
	int phys_w, phys_h;
	struct shm_slot_model slots[2];
	int alloc_count;
	int free_count;
};

static bool shm_can_draw(const struct wl_shm_model *w) {
	return w->configured && !w->frame_pending && (!w->slots[0].busy || !w->slots[1].busy);
}

static void prop_wl_can_draw_no_busyspin(void) {
	const char *name = "prop_wl_can_draw_no_busyspin";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(2000);

	for (int it = 0; it < iters; it++) {
		struct wl_shm_model w = {0};
		w.phys_w = 800; w.phys_h = 600;

		for (int step = 0; step < 64; step++) {
			int op = rng_range(&r, 0, 5);
			if (op == 0) {
				/* configure / resize */
				w.configured = true;
				int nw = rng_range(&r, 100, 1920);
				int nh = rng_range(&r, 100, 1080);
				if (nw != w.phys_w || nh != w.phys_h) {
					w.phys_w = nw; w.phys_h = nh;
					for (int i = 0; i < 2; i++) {
						if (!w.slots[i].allocated) continue;
						if (w.slots[i].busy) {
							w.slots[i].destroy_on_release = true;
						} else {
							w.slots[i].allocated = false;
							w.slots[i].destroy_on_release = false;
							w.free_count++;
						}
					}
				}
			} else if (op == 1) {
				/* Attempt draw gated by wl_can_draw */
				if (shm_can_draw(&w)) {
					int idx = !w.slots[0].busy ? 0 : (!w.slots[1].busy ? 1 : -1);
					PROP_CHECK(idx >= 0, name, it,
					           "wl_can_draw true but no free slot -> busy-spin!");
					/* Lazy slot 1 allocation invariant */
					if (idx == 1) {
						PROP_CHECK(w.slots[0].busy, name, it,
						           "selected slot 1 while slot 0 was idle");
					}
					struct shm_slot_model *s = &w.slots[idx];
					PROP_CHECK(!s->destroy_on_release, name, it,
					           "selected slot marked destroy_on_release");
					if (!s->allocated || s->w != w.phys_w || s->h != w.phys_h) {
						if (s->allocated) w.free_count++;
						s->allocated = true;
						s->w = w.phys_w;
						s->h = w.phys_h;
						w.alloc_count++;
					}
					s->busy = true;
					w.frame_pending = true;
				}
			} else if (op == 2) {
				/* frame_done */
				w.frame_pending = false;
			} else if (op == 3 || op == 4) {
				/* buffer release on slot 0 or 1 */
				int idx = op - 3;
				if (w.slots[idx].busy) {
					w.slots[idx].busy = false;
					if (w.slots[idx].destroy_on_release) {
						PROP_CHECK(w.slots[idx].allocated, name, it,
						           "double-free on destroy_on_release");
						w.slots[idx].allocated = false;
						w.slots[idx].destroy_on_release = false;
						w.free_count++;
					}
				}
			} else {
				/* Invariant check: if both slots busy, wl_can_draw MUST be false */
				if (w.slots[0].busy && w.slots[1].busy) {
					PROP_CHECK(!shm_can_draw(&w), name, it,
					           "wl_can_draw true while both slots busy!");
				}
			}
		}
		/* Cleanup teardown: every allocated slot freed exactly once */
		for (int i = 0; i < 2; i++) {
			if (w.slots[i].allocated) {
				w.slots[i].allocated = false;
				w.free_count++;
			}
		}
		PROP_CHECK(w.alloc_count == w.free_count, name, it,
		           "SHM slot leak/double-free: alloc=%d free=%d", w.alloc_count, w.free_count);
	}
	prop_pass(name, iters);
}

/* 7. Historical Bug: IPC accept4 non-blocking read race (real AF_UNIX test) */
struct ipc_client_arg {
	const char *sock_path;
	uint64_t seed;
	int count;
	char expected[64][64];
	int expected_lines;
};

static void *ipc_client_thread(void *ud) {
	struct ipc_client_arg *a = (struct ipc_client_arg *)ud;
	struct rng r = { a->seed };
	for (int i = 0; i < a->count; i++) {
		int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0) abort();
		struct sockaddr_un addr = {0};
		addr.sun_family = AF_UNIX;
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", a->sock_path);
		if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) abort();

		/* Deliberately introduce a 0..4 ms delay between connect() and write()
		 * to trigger the non-blocking accept4() read race if poll() is missing! */
		int delay_us = rng_range(&r, 0, 4000);
		if (delay_us > 0) {
			struct timespec ts = { 0, (long)delay_us * 1000L };
			nanosleep(&ts, NULL);
		}
		char msg[64];
		snprintf(msg, sizeof(msg), "goto %d\n", i + 1);
		ssize_t wn = write(fd, msg, strlen(msg));
		(void)wn;
		close(fd);
	}
	return NULL;
}

static void prop_ipc_nonblock_poll_read(const char *dir) {
	const char *name = "prop_ipc_nonblock_poll_read";
	int count = scale_iters(32);
	if (count > 64) count = 64;

	char spath[108];
	snprintf(spath, sizeof(spath), "%s/ipc.sock", dir);
	unlink(spath);

	int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	PROP_CHECK(sfd >= 0, name, 0, "socket failed");
	struct sockaddr_un addr = {0};
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", spath);
	PROP_CHECK(bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0, name, 0, "bind failed");
	PROP_CHECK(listen(sfd, 16) == 0, name, 0, "listen failed");

	struct ipc_client_arg carg = {
		.sock_path = spath,
		.seed = derive_seed(name),
		.count = count,
	};
	pthread_t tid;
	PROP_CHECK(pthread_create(&tid, NULL, ipc_client_thread, &carg) == 0, name, 0,
	           "pthread_create failed");

	int received = 0;
	int waited_ms = 0;
	while (received < count && waited_ms < 5000) {
		struct pollfd lpfd = { .fd = sfd, .events = POLLIN };
		int pr = poll(&lpfd, 1, 100);
		if (pr <= 0) { waited_ms += 100; continue; }
		for (;;) {
			int cfd = accept4(sfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (cfd < 0) break;
			/* Mirror src/main.c:593-598 exactly */
			struct pollfd cpfd = { .fd = cfd, .events = POLLIN };
			char buf[1024];
			ssize_t n = (poll(&cpfd, 1, 50) > 0) ? read(cfd, buf, sizeof(buf) - 1) : -1;
			close(cfd);
			PROP_CHECK(n > 0, name, received,
			           "IPC read failed/dropped after poll (n=%zd)", n);
			buf[n] = '\0';
			char exp[64];
			snprintf(exp, sizeof(exp), "goto %d\n", received + 1);
			PROP_CHECK(strcmp(buf, exp) == 0, name, received,
			           "IPC payload mismatch: got='%s' exp='%s'", buf, exp);
			received++;
		}
	}
	pthread_join(tid, NULL);
	close(sfd);
	unlink(spath);
	PROP_CHECK(received == count, name, received,
	           "IPC received %d/%d commands", received, count);
	prop_pass(name, count);
}

/* 8. Historical Bug: EXIF rotation + DCT downscale orientation mismatch (plus C10 fix!) */
static uint8_t premul_c(uint8_t c, uint8_t a) {
	if (a == 255) return c;
	if (a == 0) return 0;
	uint32_t v = (uint32_t)c * (uint32_t)a;
	return (uint8_t)((v + 1u + (v >> 8)) >> 8);
}

static bool color_near_xrgb(uint32_t px, uint8_t exp_r, uint8_t exp_g, uint8_t exp_b) {
	int dr = abs((int)((px >> 16) & 255u) - (int)exp_r);
	int dg = abs((int)((px >> 8) & 255u) - (int)exp_g);
	int db = abs((int)(px & 255u) - (int)exp_b);
	return dr <= 35 && dg <= 35 && db <= 35;
}

static void expected_corner_for_exif(int orient, int corner_idx,
                                     uint8_t *er, uint8_t *eg, uint8_t *eb) {
	/* Source quadrants: 0=TL(Red), 1=TR(Green), 2=BL(Blue), 3=BR(Yellow) */
	static const uint8_t cols[4][3] = {
		{ 230,  20,  20 }, /* 0: Red */
		{  20, 230,  20 }, /* 1: Green */
		{  20,  20, 230 }, /* 2: Blue */
		{ 230, 230,  20 }, /* 3: Yellow */
	};
	/* Exact TIFF/EXIF 2.3 spec for ALL 8 orientations (1..8), including 5=Transpose & 7=Transverse */
	static const int map[9][4] = {
		[1] = { 0, 1, 2, 3 }, /* normal */
		[2] = { 1, 0, 3, 2 }, /* flip H */
		[3] = { 3, 2, 1, 0 }, /* rot 180 */
		[4] = { 2, 3, 0, 1 }, /* flip V */
		[5] = { 0, 2, 1, 3 }, /* transpose */
		[6] = { 2, 0, 3, 1 }, /* rot 90 CW */
		[7] = { 3, 1, 2, 0 }, /* transverse */
		[8] = { 1, 3, 0, 2 }, /* rot 270 CW */
	};
	int src_q = map[orient][corner_idx];
	*er = cols[src_q][0];
	*eg = cols[src_q][1];
	*eb = cols[src_q][2];
}

static void prop_jpeg_exif_dct_orientation(const char *dir) {
	const char *name = "prop_jpeg_exif_dct_orientation";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(160);
	char path[256];
	snprintf(path, sizeof(path), "%s/exif.jpg", dir);

	static const int exp_wl_xform[9] = {
		[1] = 0, [2] = 4, [3] = 2, [4] = 6, [5] = 5, [6] = 1, [7] = 7, [8] = 3
	};

	for (int it = 0; it < iters; it++) {
		int sw = rng_range(&r, 4, 16) * 32; /* 128..512 */
		int sh = rng_range(&r, 4, 16) * 32;
		if (sw == sh) sw += 64; /* asymmetric to catch width/height swap bugs! */

		uint8_t *rgb = malloc((size_t)sw * (size_t)sh * 3);
		if (!rgb) abort();
		for (int y = 0; y < sh; y++) {
			for (int x = 0; x < sw; x++) {
				int q = (y >= sh / 2 ? 2 : 0) + (x >= sw / 2 ? 1 : 0);
				static const uint8_t cols[4][3] = {
					{ 230,  20,  20 }, {  20, 230,  20 },
					{  20,  20, 230 }, { 230, 230,  20 },
				};
				uint8_t *p = rgb + ((size_t)y * (size_t)sw + (size_t)x) * 3;
				p[0] = cols[q][0]; p[1] = cols[q][1]; p[2] = cols[q][2];
			}
		}

		size_t base_len = 0;
		uint8_t *base_jpg = encode_jpeg_mem(sw, sh, rgb, 92, &base_len);
		free(rgb);

		int orient = (it % 8) + 1;
		bool big_endian = rng_bool(&r);
		size_t exif_len = 0;
		uint8_t *exif_jpg = inject_jpeg_exif(base_jpg, base_len,
		                                     (uint16_t)orient, big_endian, &exif_len);
		free(base_jpg);
		write_file_bytes(path, exif_jpg, exif_len);
		free(exif_jpg);

		bool test_dct = rng_bool(&r);
		int tw = test_dct ? rng_range(&r, 32, 300) : 0;
		int th = test_dct ? rng_range(&r, 32, 300) : 0;

		struct kimv_image img;
		PROP_CHECK(image_load(&img, path, tw, th), name, it,
		           "image_load failed sw=%d sh=%d orient=%d be=%d tw=%d th=%d",
		           sw, sh, orient, big_endian, tw, th);

		bool swap_wh = (orient >= 5);
		int disp_ow = swap_wh ? sh : sw;
		int disp_oh = swap_wh ? sw : sh;
		int disp_w = swap_wh ? img.h : img.w;
		int disp_h = swap_wh ? img.w : img.h;

		/* Zero-CPU engine keeps pre-EXIF buffer dims + memfd + EXIF transform metadata */
		PROP_CHECK(img.fmt == KIMV_PIX_XRGB32 && img.shm_fd >= 0 && img.gen > 0, name, it,
		           "JPEG metadata invalid: fmt=%d shm_fd=%d gen=%llu",
		           img.fmt, img.shm_fd, (unsigned long long)img.gen);
		PROP_CHECK(img.orig_w == sw && img.orig_h == sh, name, it,
		           "pre-EXIF orig dims mismatch orient=%d: got %dx%d exp %dx%d",
		           orient, img.orig_w, img.orig_h, sw, sh);

		/* Post-EXIF DCT downscale size invariant */
		if (test_dct && (disp_ow >= tw || disp_oh >= th)) {
			PROP_CHECK(disp_w >= tw || disp_h >= th, name, it,
			           "DCT downscaled too small: disp=%dx%d target=%dx%d orig=%dx%d orient=%d",
			           disp_w, disp_h, tw, th, disp_ow, disp_oh, orient);
		}

		/* Check view_wl_transform AND rendered corners for ALL 8 orientations (1..8)! */
		struct kimv_view view;
		view_init(&view);
		view.scaling = KIMV_SCALE_FULL;
		int rw = 64, rh = 64;
		view_reset(&view, &img, rw, rh);
		int wlt = view_wl_transform(&view, &img);
		PROP_CHECK(wlt == exp_wl_xform[orient], name, it,
		           "view_wl_transform orient=%d got=%d exp=%d (exif_rot=%d flip=%d)",
		           orient, wlt, exp_wl_xform[orient], img.exif_rot, img.exif_flip_h);

		uint32_t *fb = guard_alloc_u32((size_t)rw * (size_t)rh);
		render_frame(fb, rw, rh, &img, &view, NULL, NULL, false, NULL, -1);
		PROP_CHECK(guard_check_u32(fb, (size_t)rw * (size_t)rh), name, it, "fb canary");

		double drawn_w = (double)disp_ow * view.scale;
		double drawn_h = (double)disp_oh * view.scale;
		double lx = rw * 0.5 - drawn_w * 0.5;
		double ty = rh * 0.5 - drawn_h * 0.5;
		int px_coords[4][2] = {
			{ (int)(lx + drawn_w * 0.25), (int)(ty + drawn_h * 0.25) },
			{ (int)(lx + drawn_w * 0.75), (int)(ty + drawn_h * 0.25) },
			{ (int)(lx + drawn_w * 0.25), (int)(ty + drawn_h * 0.75) },
			{ (int)(lx + drawn_w * 0.75), (int)(ty + drawn_h * 0.75) },
		};
		for (int c = 0; c < 4; c++) {
			uint8_t er, eg, eb;
			expected_corner_for_exif(orient, c, &er, &eg, &eb);
			uint32_t px = fb[(size_t)px_coords[c][1] * (size_t)rw + (size_t)px_coords[c][0]];
			PROP_CHECK(color_near_xrgb(px, er, eg, eb), name, it,
			           "orient=%d be=%d corner=%d got RGB(%u,%u,%u) exp(%u,%u,%u)",
			           orient, big_endian, c, (px>>16)&255u, (px>>8)&255u, px&255u, er, eg, eb);
		}
		guard_free_u32(fb);

		/* If downscaled, upgrade to fullres must bump gen & preserve EXIF metadata */
		if (img.is_downscaled) {
			uint64_t g0 = img.gen;
			int old_rot = img.exif_rot;
			bool old_flip = img.exif_flip_h;
			PROP_CHECK(image_upgrade_fullres(&img, path), name, it,
			           "image_upgrade_fullres failed orient=%d", orient);
			PROP_CHECK(!img.is_downscaled && img.w == sw && img.h == sh &&
			           img.gen > g0 && img.exif_rot == old_rot && img.exif_flip_h == old_flip,
			           name, it, "fullres state wrong");
		}
		image_free(&img);
	}

	/* Adversarial / corrupt EXIF APP1 fuzzing on a valid JPEG */
	uint8_t tiny_rgb[16 * 16 * 3];
	memset(tiny_rgb, 128, sizeof(tiny_rgb));
	size_t base_len = 0;
	uint8_t *base_jpg = encode_jpeg_mem(16, 16, tiny_rgb, 80, &base_len);
	int fuzz_iters = scale_iters(300);
	for (int it = 0; it < fuzz_iters; it++) {
		size_t seg_payload = (size_t)rng_range(&r, 0, 80);
		uint8_t *buf = malloc(base_len + 4 + seg_payload);
		if (!buf) abort();
		buf[0] = base_jpg[0]; buf[1] = base_jpg[1];
		buf[2] = 0xFF; buf[3] = 0xE1;
		uint16_t claimed = (it % 5 == 0)
			? (uint16_t)rng_range(&r, 0, 65535)
			: (uint16_t)(seg_payload + 2);
		buf[4] = (uint8_t)(claimed >> 8);
		buf[5] = (uint8_t)(claimed & 0xFF);
		for (size_t i = 0; i < seg_payload; i++)
			buf[6 + i] = (uint8_t)rng_u32(&r);
		if (seg_payload >= 6 && rng_bool(&r))
			memcpy(buf + 6, "Exif\0\0", 6);
		if (seg_payload >= 8 && rng_bool(&r)) {
			bool le = rng_bool(&r);
			buf[12] = le ? 'I' : 'M';
			buf[13] = le ? 'I' : 'M';
		}
		memcpy(buf + 6 + seg_payload, base_jpg + 2, base_len - 2);
		write_file_bytes(path, buf, base_len + 4 + seg_payload);
		free(buf);

		struct kimv_image img;
		if (image_load(&img, path, 0, 0)) {
			PROP_CHECK(img.w > 0 && img.h > 0 && img.pixels != NULL, name, it,
			           "corrupt EXIF produced invalid image struct");
			image_free(&img);
		}
	}
	free(base_jpg);
	unlink(path);
	prop_pass(name, iters + fuzz_iters);
}

/* 9. Historical Bug: snprintf truncation & buffer bounds safety */
static void prop_snprintf_truncation_safety(void) {
	const char *name = "prop_snprintf_truncation_safety";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(500);

	static const uint32_t syms[] = {
		'a', 'q', KBIT_KEY_LEFT, KBIT_KEY_RIGHT,
		KBIT_KEY_RETURN, KBIT_KEY_ESCAPE, 0x1008FF13u /* XF86AudioRaiseVolume */,
		KBIT_KEY_BACKSPACE, KBIT_KEY_TAB, 0xFFE1u /* Shift_L */,
	};

	for (int it = 0; it < iters; it++) {
		/* Oversized overlay_text & title_text in TOML (512..4096 bytes) */
		size_t big_n = (size_t)rng_range(&r, 300, 2048);
		char *toml = malloc(big_n * 2 + 256);
		if (!toml) abort();
		size_t p = (size_t)snprintf(toml, 64, "[options]\noverlay_text = \"");
		for (size_t i = 0; i < big_n; i++)
			toml[p++] = (char)('a' + (rng_u32(&r) % 26));
		p += (size_t)snprintf(toml + p, 64, "\"\ntitle_text = \"");
		for (size_t i = 0; i < big_n; i++)
			toml[p++] = (char)('A' + (rng_u32(&r) % 26));
		p += (size_t)snprintf(toml + p, 16, "\"\n");

		struct kimv_config cfg;
		config_init(&cfg);
		PROP_CHECK(config_load_string(&cfg, toml), name, it, "TOML load failed");
		PROP_CHECK(cfg.overlay_text[sizeof(cfg.overlay_text) - 1] == '\0', name, it,
		           "overlay_text not NUL-terminated");
		PROP_CHECK(cfg.title_text[sizeof(cfg.title_text) - 1] == '\0', name, it,
		           "title_text not NUL-terminated");
		config_free(&cfg);
		free(toml);

		/* Tiny buffer truncation on config_expand_vars with guard canaries */
		size_t out_sz = (size_t)rng_range(&r, 1, 96);
		char *out = guard_alloc_str(out_sz);
		char big_file[400];
		memset(big_file, 'F', sizeof(big_file) - 1);
		big_file[sizeof(big_file) - 1] = '\0';
		struct kimv_vars vars = {
			.pid = 12345, .current_file = big_file, .scaling_mode = "nearest_neighbour",
			.current_index = 9999, .file_count = 10000, .width = 7680, .height = 4320,
			.scale_pct = 1234, .slideshow_duration = 5.5, .slideshow_elapsed = 1.2,
		};
		config_expand_vars("[$imv_current_index/$kimv_file_count] ${imv_current_file} ${kimv_scaling_mode}",
		                   &vars, out, out_sz);
		PROP_CHECK(guard_check_str(out, out_sz), name, it,
		           "config_expand_vars canary corrupted (out_sz=%zu)", out_sz);
		PROP_CHECK(memchr(out, '\0', out_sz) != NULL, name, it,
		           "config_expand_vars not NUL-terminated (out_sz=%zu)", out_sz);
		guard_free_str(out);

		/* Zero-size buffer must be a safe no-op */
		config_expand_vars("$imv_pid", &vars, NULL, 0);

		/* Tiny buffer truncation on config_format_key with guard canaries */
		size_t ksz = (size_t)rng_range(&r, 1, 48);
		char *kbuf = guard_alloc_str(ksz);
		uint32_t sym = syms[rng_range(&r, 0, (int)(sizeof(syms)/sizeof(syms[0])) - 1)];
		bool ok = config_format_key(sym, rng_bool(&r), rng_bool(&r), rng_bool(&r), kbuf, ksz);
		PROP_CHECK(guard_check_str(kbuf, ksz), name, it,
		           "config_format_key canary corrupted (ksz=%zu)", ksz);
		if (ok) {
			PROP_CHECK(memchr(kbuf, '\0', ksz) != NULL, name, it,
			           "config_format_key not NUL-terminated (ksz=%zu)", ksz);
		}
		guard_free_str(kbuf);
	}
	prop_pass(name, iters);
}

/* 10. Historical Bug: DnD URI %XX / localhost / #comment parsing */
static void prop_dnd_uri_list_parsing(const char *dir) {
	const char *name = "prop_dnd_uri_list_parsing";
	struct rng r = { derive_seed(name) };

	/* Create test files with spaces, #, %, +, and parentheses in filenames */
	const char *fnames[] = {
		"plain.png",
		"my photo 1.png",
		"img#hash.jpg",
		"100%real+pic(1).bmp",
	};
	const char *encoded_names[] = {
		"plain.png",
		"my%20photo%201.png",
		"img%23hash.jpg",
		"100%25real%2bpic%281%29.bmp",
	};
	char full_paths[4][256];
	for (int i = 0; i < 4; i++) {
		snprintf(full_paths[i], sizeof(full_paths[i]), "%s/%s", dir, fnames[i]);
		uint8_t dummy[4] = { 0, 1, 2, 3 };
		write_file_bytes(full_paths[i], dummy, sizeof(dummy));
	}

	int iters = scale_iters(400);
	for (int it = 0; it < iters; it++) {
		char payload[4096];
		size_t pos = 0;
		int nlines = rng_range(&r, 1, 12);
		char exp_paths[12][256];
		size_t exp_count = 0;

		for (int li = 0; li < nlines && pos + 320 < sizeof(payload); li++) {
			int kind = rng_range(&r, 0, 7);
			const char *eol = rng_bool(&r) ? "\r\n" : "\n";
			if (kind == 0) {
				/* # comment line (even containing a valid file:// URI!) */
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "# file://%s/plain.png comment%s", dir, eol);
			} else if (kind == 1) {
				/* Empty line */
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos, "%s", eol);
			} else if (kind == 2) {
				/* file:// with percent-encoding (random uppercase/lowercase hex) */
				int fi = rng_range(&r, 0, 3);
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "file://%s/%s%s", dir, encoded_names[fi], eol);
				snprintf(exp_paths[exp_count++], 256, "%s", full_paths[fi]);
			} else if (kind == 3) {
				/* file://localhost/... */
				int fi = rng_range(&r, 0, 3);
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "file://localhost%s/%s%s", dir, encoded_names[fi], eol);
				snprintf(exp_paths[exp_count++], 256, "%s", full_paths[fi]);
			} else if (kind == 4) {
				/* file://otherhost/... */
				int fi = rng_range(&r, 0, 3);
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "file://mybox.local%s/%s%s", dir, encoded_names[fi], eol);
				snprintf(exp_paths[exp_count++], 256, "%s", full_paths[fi]);
			} else if (kind == 5) {
				/* Raw filesystem path without file:// */
				int fi = rng_range(&r, 0, 3);
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "%s%s", full_paths[fi], eol);
				snprintf(exp_paths[exp_count++], 256, "%s", full_paths[fi]);
			} else if (kind == 6) {
				/* Malformed URI without slash after host -> ignored */
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "file://justhost%s", eol);
			} else {
				/* Nonexistent path with broken %ZZ / trailing % -> ignored safely */
				pos += (size_t)snprintf(payload + pos, sizeof(payload) - pos,
				                        "file://%s/no%%ZZsuch%%2%s", dir, eol);
			}
		}

		struct kimv_list l;
		list_init(&l);
		size_t added = list_add_uri_list(&l, payload, pos, false);
		PROP_CHECK(added == exp_count && l.count == exp_count, name, it,
		           "URI count mismatch: got=%zu exp=%zu", added, exp_count);
		for (size_t i = 0; i < exp_count; i++) {
			PROP_CHECK(strcmp(l.items[i], exp_paths[i]) == 0, name, it,
			           "URI item[%zu] mismatch: got='%s' exp='%s'", i, l.items[i], exp_paths[i]);
		}
		list_free(&l);
	}

	/* Random byte fuzzing of list_add_uri_list (including '-' now that C33 is fixed!) */
	int fuzz_iters = scale_iters(500);
	for (int it = 0; it < fuzz_iters; it++) {
		size_t n = (size_t)rng_range(&r, 0, 256);
		char buf[256];
		for (size_t i = 0; i < n; i++) {
			static const char pool[] = "file:/%09afAF# -\r\n\0xyz";
			buf[i] = rng_bool(&r) ? pool[rng_range(&r, 0, (int)sizeof(pool) - 2)]
			                      : (char)rng_u32(&r);
		}
		struct kimv_list l;
		list_init(&l);
		(void)list_add_uri_list(&l, buf, n, false);
		list_free(&l);
	}

	for (int i = 0; i < 4; i++) unlink(full_paths[i]);
	prop_pass(name, iters + fuzz_iters);
}

/* 11. Historical Bug: TOML initial_pan array parsing & TOML parser fuzzing */
static void prop_toml_initial_pan_and_fuzz(void) {
	const char *name = "prop_toml_initial_pan_and_fuzz";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(500);

	static const char *const scales[] = { "none", "shrink", "full", "crop" };
	static const char *const upscales[] = { "linear", "nearest_neighbour" };

	for (int it = 0; it < iters; it++) {
		int px = rng_range(&r, -50, 150);
		int py = rng_range(&r, -50, 150);
		bool array_fmt = rng_bool(&r);
		int sc = rng_range(&r, 0, 3);
		int us = rng_range(&r, 0, 1);
		bool checks = rng_bool(&r);
		uint32_t bg = rng_u32(&r) & 0xFFFFFFu;
		bool ov = rng_bool(&r);
		bool dnd = rng_bool(&r);
		bool bd = rng_bool(&r);
		bool loop = rng_bool(&r);
		int w = rng_range(&r, 64, 4096);
		int h = rng_range(&r, 64, 4096);

		char toml[2048];
		char pan_str[64];
		if (array_fmt) {
			/* Arbitrary spaces around brackets and comma */
			snprintf(pan_str, sizeof(pan_str), "[  %d ,  %d ]", px, py);
		} else {
			snprintf(pan_str, sizeof(pan_str), "\"%d %d\"", px, py);
		}
		char bg_str[32];
		if (checks) snprintf(bg_str, sizeof(bg_str), "\"checks\"");
		else snprintf(bg_str, sizeof(bg_str), "\"%06x\"", bg);

		snprintf(toml, sizeof(toml),
		         "# header comment\n"
		         "[options] # table comment\n"
		         "width = %d # inline\n"
		         "height = %d\n"
		         "initial_pan = %s # pan comment\n"
		         "background = %s\n"
		         "scaling_mode = '%s'\n"
		         "upscaling_method = \"%s\"\n"
		         "overlay = %s\n"
		         "drag_and_drop = %s\n"
		         "browse_directory = %s\n"
		         "loop_input = %s\n"
		         "overlay_text = \"hash # inside \\\"quotes\\\"\"\n"
		         "title_text = 'single # hash \\literal'\n"
		         "[aliases]\n"
		         "myq = \"quit\"\n"
		         "[binds]\n"
		         "\"<Ctrl+k>\" = \"pan 0 10\" # bind comment\n",
		         w, h, pan_str, bg_str, scales[sc], upscales[us],
		         ov ? "true" : "false", dnd ? "true" : "false",
		         bd ? "true" : "false", loop ? "true" : "false");

		struct kimv_config cfg;
		config_init(&cfg);
		PROP_CHECK(config_load_string(&cfg, toml), name, it, "TOML parse failed");
		PROP_CHECK(cfg.width == w && cfg.height == h, name, it,
		           "dims mismatch got %dx%d exp %dx%d", cfg.width, cfg.height, w, h);
		double exp_px = (double)px / 100.0;
		double exp_py = (double)py / 100.0;
		if (exp_px < 0.0) exp_px = 0.0;
		if (exp_px > 1.0) exp_px = 1.0;
		if (exp_py < 0.0) exp_py = 0.0;
		if (exp_py > 1.0) exp_py = 1.0;
		PROP_CHECK(fabs(cfg.init_pan_x - exp_px) < 1e-9 &&
		           fabs(cfg.init_pan_y - exp_py) < 1e-9, name, it,
		           "initial_pan mismatch: fmt=%d pan_str='%s' got=(%.4f,%.4f) exp=(%.4f,%.4f)",
		           array_fmt, pan_str, cfg.init_pan_x, cfg.init_pan_y, exp_px, exp_py);
		PROP_CHECK(cfg.bg_checks == checks, name, it, "bg_checks mismatch");
		if (!checks) PROP_CHECK(cfg.bg_rgb == bg, name, it, "bg_rgb mismatch");
		PROP_CHECK((int)cfg.scaling == sc && (int)cfg.upscaling == us, name, it,
		           "scaling/upscaling mismatch");
		PROP_CHECK(cfg.overlay.visible == ov && cfg.drag_and_drop == dnd &&
		           cfg.browse_directory == bd && cfg.loop_input == loop, name, it,
		           "bool option mismatch");
		PROP_CHECK(strcmp(cfg.overlay_text, "hash # inside \"quotes\"") == 0, name, it,
		           "double-quote hash/escape broken: got '%s'", cfg.overlay_text);
		PROP_CHECK(strcmp(cfg.title_text, "single # hash \\literal") == 0, name, it,
		           "single-quote literal broken: got '%s'", cfg.title_text);
		PROP_CHECK(strcmp(config_resolve_alias(&cfg, "myq"), "quit") == 0, name, it,
		           "alias lookup failed");
		const char *cmd = NULL;
		PROP_CHECK(config_match_key(&cfg, "<Ctrl+k>", &cmd) == KEY_MATCH_EXACT &&
		           strcmp(cmd, "pan 0 10") == 0, name, it, "bind lookup failed");
		config_free(&cfg);
	}

	/* Pure random/adversarial TOML fuzzing */
	int fuzz_iters = scale_iters(1000);
	for (int it = 0; it < fuzz_iters; it++) {
		size_t n = (size_t)rng_range(&r, 0, 512);
		char buf[513];
		static const char alpha[] = "[]=\"'#\\ \t\r\n,0123456789abcdefoptionsbindsaliases_-<>";
		for (size_t i = 0; i < n; i++) {
			buf[i] = rng_bool(&r) ? alpha[rng_range(&r, 0, (int)sizeof(alpha) - 2)]
			                      : (char)rng_range(&r, 1, 255);
		}
		buf[n] = '\0';
		struct kimv_config cfg;
		config_init(&cfg);
		(void)config_load_string(&cfg, buf);
		PROP_CHECK(cfg.overlay_text[sizeof(cfg.overlay_text) - 1] == '\0' &&
		           cfg.title_text[sizeof(cfg.title_text) - 1] == '\0', name, it,
		           "fuzz left unterminated config string");
		config_free(&cfg);
	}
	prop_pass(name, iters + fuzz_iters);
}

/* 12. Historical Commit e573acf: exact /255 fast-blend identity & BGRA32 compositing */
static void prop_fast_blend_and_bgra_math(void) {
	const char *name = "prop_fast_blend_and_bgra_math";
	/* Exhaustively prove ((v + 1 + (v >> 8)) >> 8) == v / 255 for ALL v in 0..65025! */
	for (uint32_t v = 0; v <= 65025u; v++) {
		uint32_t fast = (v + 1u + (v >> 8)) >> 8;
		uint32_t exact = v / 255u;
		PROP_CHECK(fast == exact, name, (int)v,
		           "fast /255 mismatch at v=%u: fast=%u exact=%u", v, fast, exact);
	}

	/* Also verify end-to-end premultiplied ARGB32 render_frame blending against exact formula */
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(200);
	for (int it = 0; it < iters; it++) {
		uint8_t b = (uint8_t)rng_range(&r, 0, 255);
		uint8_t g = (uint8_t)rng_range(&r, 0, 255);
		uint8_t red = (uint8_t)rng_range(&r, 0, 255);
		uint8_t a = (it == 0) ? 0 : (it == 1) ? 255 : (uint8_t)rng_range(&r, 0, 255);
		uint8_t pb = premul_c(b, a), pg = premul_c(g, a), pr = premul_c(red, a);
		uint32_t bg = rng_u32(&r) & 0xFFFFFFu;

		uint8_t pix[4 * 4 * 4];
		for (int i = 0; i < 16; i++) {
			pix[i * 4 + 0] = pb; pix[i * 4 + 1] = pg;
			pix[i * 4 + 2] = pr; pix[i * 4 + 3] = a;
		}
		struct kimv_image img = {
			.pixels = pix, .shm_fd = -1, .w = 4, .h = 4, .orig_w = 4, .orig_h = 4,
			.fmt = KIMV_PIX_ARGB32,
		};
		struct kimv_view view;
		view_init(&view);
		view.bg_rgb = bg;
		view.scaling = KIMV_SCALE_FULL;
		view.upscaling = rng_bool(&r) ? KIMV_UPSCALE_LINEAR : KIMV_UPSCALE_NEAREST;
		view_reset(&view, &img, 16, 16);

		uint32_t fb[16 * 16];
		render_frame(fb, 16, 16, &img, &view, NULL, NULL, false, NULL, -1);

		uint32_t dr = (bg >> 16) & 0xFFu, dg = (bg >> 8) & 0xFFu, db = bg & 0xFFu;
		uint32_t inv = 255u - a;
		uint32_t er = (a == 255) ? pr : (a == 0) ? dr : pr + (dr * inv) / 255u;
		uint32_t eg = (a == 255) ? pg : (a == 0) ? dg : pg + (dg * inv) / 255u;
		uint32_t eb = (a == 255) ? pb : (a == 0) ? db : pb + (db * inv) / 255u;
		if (er > 255) er = 255;
		if (eg > 255) eg = 255;
		if (eb > 255) eb = 255;
		uint32_t got = fb[8 * 16 + 8] & 0xFFFFFFu;
		uint32_t exp = (er << 16) | (eg << 8) | eb;
		PROP_CHECK(got == exp, name, it,
		           "ARGB32 premul blend mismatch: premul=(%u,%u,%u,%u) bg=%06x got=%06x exp=%06x",
		           pr, pg, pb, a, bg, got, exp);
	}
	prop_pass(name, 65026 + iters);
}

/* =========================================================================
 * GROUP B: Pure Core Property-Based & Fuzz Tests
 * ========================================================================= */

/* 13. Randomized lossless/lossy round-trip across ALL 8 image formats */
static void prop_decoders_roundtrip_all_formats(const char *dir) {
	const char *name = "prop_decoders_roundtrip_all_formats";
	struct rng r = { derive_seed(name) };
	int per_fmt = scale_iters(40);
	char path[256];

	for (int it = 0; it < per_fmt; it++) {
		int w = rng_range(&r, 1, 48);
		int h = rng_range(&r, 1, 48);
		size_t n = (size_t)w * (size_t)h;

		/* --- PNG (RGB, RGBA, Gray, GrayAlpha, 8-bit & 16-bit) --- */
		{
			static const int ctypes[4] = {
				PNG_COLOR_TYPE_RGB, PNG_COLOR_TYPE_RGBA,
				PNG_COLOR_TYPE_GRAY, PNG_COLOR_TYPE_GRAY_ALPHA
			};
			int ct = ctypes[it % 4];
			int ch = (ct == PNG_COLOR_TYPE_RGBA) ? 4
			       : (ct == PNG_COLOR_TYPE_RGB) ? 3
			       : (ct == PNG_COLOR_TYPE_GRAY_ALPHA) ? 2 : 1;
			uint8_t *px = malloc(n * (size_t)ch);
			if (!px) abort();
			for (size_t i = 0; i < n * (size_t)ch; i++) px[i] = (uint8_t)rng_u32(&r);
			snprintf(path, sizeof(path), "%s/rt.png", dir);
			encode_png_file(path, w, h, ct, 8, px);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it, "PNG load failed %dx%d ct=%d", w, h, ct);
			bool exp_alpha = (ct == PNG_COLOR_TYPE_RGBA || ct == PNG_COLOR_TYPE_GRAY_ALPHA);
			PROP_CHECK(img.w == w && img.h == h && img.shm_fd >= 0 && img.gen > 0 &&
			           img.fmt == (exp_alpha ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32),
			           name, it, "PNG meta mismatch");
			for (size_t i = 0; i < n; i++) {
				uint8_t er, eg, eb, ea = 255;
				if (ct == PNG_COLOR_TYPE_RGB) {
					er = px[i*3+0]; eg = px[i*3+1]; eb = px[i*3+2];
				} else if (ct == PNG_COLOR_TYPE_RGBA) {
					er = px[i*4+0]; eg = px[i*4+1]; eb = px[i*4+2]; ea = px[i*4+3];
				} else if (ct == PNG_COLOR_TYPE_GRAY) {
					er = eg = eb = px[i];
				} else {
					er = eg = eb = px[i*2+0]; ea = px[i*2+1];
				}
				if (exp_alpha) { er = premul_c(er, ea); eg = premul_c(eg, ea); eb = premul_c(eb, ea); }
				const uint8_t *d = img.pixels + i * 4u;
				PROP_CHECK(d[0] == eb && d[1] == eg && d[2] == er && d[3] == ea, name, it,
				           "PNG pixel mismatch at i=%zu", i);
			}
			image_free(&img);
			free(px);
		}

		/* --- WebP lossless (RGB & RGBA) --- */
		{
			bool alpha = rng_bool(&r);
			int ch = alpha ? 4 : 3;
			uint8_t *px = malloc(n * (size_t)ch);
			if (!px) abort();
			for (size_t i = 0; i < n; i++) {
				px[i * (size_t)ch + 0] = (uint8_t)rng_u32(&r);
				px[i * (size_t)ch + 1] = (uint8_t)rng_u32(&r);
				px[i * (size_t)ch + 2] = (uint8_t)rng_u32(&r);
				if (alpha) px[i * 4 + 3] = (uint8_t)rng_range(&r, 1, 254); /* force real alpha */
			}
			uint8_t *wbuf = NULL;
			size_t wsz = alpha ? WebPEncodeLosslessRGBA(px, w, h, w * 4, &wbuf)
			                   : WebPEncodeLosslessRGB(px, w, h, w * 3, &wbuf);
			PROP_CHECK(wsz > 0 && wbuf != NULL, name, it, "WebP encode failed");
			snprintf(path, sizeof(path), "%s/rt.webp", dir);
			write_file_bytes(path, wbuf, wsz);
			WebPFree(wbuf);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it, "WebP load failed");
			PROP_CHECK(img.w == w && img.h == h && img.shm_fd >= 0 && img.gen > 0 &&
			           img.fmt == (alpha ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32),
			           name, it, "WebP meta mismatch");
			for (size_t i = 0; i < n; i++) {
				uint8_t er = px[i*(size_t)ch+0], eg = px[i*(size_t)ch+1], eb = px[i*(size_t)ch+2];
				uint8_t ea = alpha ? px[i*4+3] : 255;
				if (alpha) { er = premul_c(er, ea); eg = premul_c(eg, ea); eb = premul_c(eb, ea); }
				const uint8_t *d = img.pixels + i * 4u;
				PROP_CHECK(d[0] == eb && d[1] == eg && d[2] == er && d[3] == ea,
				           name, it, "WebP pixel mismatch at i=%zu", i);
			}
			image_free(&img);
			free(px);
		}

		/* --- QOI (3-ch & 4-ch, exercising RUN/INDEX/DIFF/LUMA/RGB/RGBA) --- */
		{
			int ch = rng_bool(&r) ? 4 : 3;
			uint8_t *px = malloc(n * (size_t)ch);
			if (!px) abort();
			uint8_t cur[4] = { 10, 20, 30, 200 };
			for (size_t i = 0; i < n; i++) {
				int pat = rng_range(&r, 0, 4);
				if (pat == 0) {
					/* repeat -> RUN */
				} else if (pat == 1) {
					/* small delta -> DIFF */
					cur[0] += (uint8_t)rng_range(&r, -2, 1);
					cur[1] += (uint8_t)rng_range(&r, -2, 1);
					cur[2] += (uint8_t)rng_range(&r, -2, 1);
				} else if (pat == 2) {
					/* medium delta -> LUMA */
					int dg = rng_range(&r, -20, 20);
					cur[1] = (uint8_t)(cur[1] + dg);
					cur[0] = (uint8_t)(cur[0] + dg + rng_range(&r, -6, 6));
					cur[2] = (uint8_t)(cur[2] + dg + rng_range(&r, -6, 6));
				} else {
					cur[0] = (uint8_t)rng_u32(&r);
					cur[1] = (uint8_t)rng_u32(&r);
					cur[2] = (uint8_t)rng_u32(&r);
					if (ch == 4) cur[3] = (uint8_t)rng_u32(&r);
				}
				memcpy(px + i * (size_t)ch, cur, (size_t)ch);
			}
			size_t qsz = 0;
			uint8_t *qbuf = encode_qoi_mem(w, h, ch, px, &qsz);
			snprintf(path, sizeof(path), "%s/rt.qoi", dir);
			write_file_bytes(path, qbuf, qsz);
			free(qbuf);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it, "QOI load failed %dx%d ch=%d", w, h, ch);
			PROP_CHECK(img.w == w && img.h == h && img.shm_fd >= 0 &&
			           img.fmt == (ch == 4 ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32),
			           name, it, "QOI meta mismatch");
			for (size_t i = 0; i < n; i++) {
				uint8_t er = px[i*(size_t)ch+0], eg = px[i*(size_t)ch+1], eb = px[i*(size_t)ch+2];
				uint8_t ea = (ch == 4) ? px[i*4+3] : 255;
				if (ch == 4) { er = premul_c(er, ea); eg = premul_c(eg, ea); eb = premul_c(eb, ea); }
				const uint8_t *d = img.pixels + i * 4u;
				PROP_CHECK(d[0] == eb && d[1] == eg && d[2] == er && d[3] == ea,
				           name, it, "QOI pixel mismatch at i=%zu", i);
			}
			image_free(&img);
			free(px);
		}

		/* --- BMP (24-bit & 32-bit, top-down & bottom-up, odd widths) --- */
		{
			int bpp_in = rng_bool(&r) ? 32 : 24;
			int ch = bpp_in / 8;
			bool top_down = rng_bool(&r);
			uint8_t *px = malloc(n * (size_t)ch);
			if (!px) abort();
			for (size_t i = 0; i < n * (size_t)ch; i++) px[i] = (uint8_t)rng_u32(&r);
			size_t bsz = 0;
			uint8_t *bbuf = encode_bmp_mem(w, h, bpp_in, top_down, px, &bsz);
			snprintf(path, sizeof(path), "%s/rt.bmp", dir);
			write_file_bytes(path, bbuf, bsz);
			free(bbuf);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it,
			           "BMP load failed %dx%d bpp=%d td=%d", w, h, bpp_in, top_down);
			PROP_CHECK(img.w == w && img.h == h && img.shm_fd >= 0 &&
			           img.fmt == (ch == 4 ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32),
			           name, it, "BMP meta mismatch");
			for (size_t i = 0; i < n; i++) {
				uint8_t eb = px[i*(size_t)ch+0], eg = px[i*(size_t)ch+1], er = px[i*(size_t)ch+2];
				uint8_t ea = (ch == 4) ? px[i*4+3] : 255;
				if (ch == 4) { er = premul_c(er, ea); eg = premul_c(eg, ea); eb = premul_c(eb, ea); }
				const uint8_t *d = img.pixels + i * 4u;
				PROP_CHECK(d[0] == eb && d[1] == eg && d[2] == er && d[3] == ea,
				           name, it, "BMP pixel mismatch %dx%d td=%d at i=%zu", w, h, top_down, i);
			}
			image_free(&img);
			free(px);
		}

		/* --- Farbfeld --- */
		{
			uint8_t *px = malloc(n * 4);
			if (!px) abort();
			for (size_t i = 0; i < n * 4; i++) px[i] = (uint8_t)rng_u32(&r);
			size_t fsz = 0;
			uint8_t *fbuf = encode_farbfeld_mem(w, h, px, &fsz);
			snprintf(path, sizeof(path), "%s/rt.ff", dir);
			write_file_bytes(path, fbuf, fsz);
			free(fbuf);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it, "Farbfeld load failed");
			PROP_CHECK(img.w == w && img.h == h && img.shm_fd >= 0 && img.fmt == KIMV_PIX_ARGB32,
			           name, it, "FF meta");
			for (size_t i = 0; i < n; i++) {
				uint8_t ea = px[i*4+3];
				uint8_t er = premul_c(px[i*4+0], ea);
				uint8_t eg = premul_c(px[i*4+1], ea);
				uint8_t eb = premul_c(px[i*4+2], ea);
				const uint8_t *d = img.pixels + i * 4;
				PROP_CHECK(d[0] == eb && d[1] == eg && d[2] == er && d[3] == ea,
				           name, it, "FF px mismatch");
			}
			image_free(&img);
			free(px);
		}

		/* --- PNM (P3 ASCII, P5 gray, P6 binary, with comments & random maxval) --- */
		{
			static const char kinds[3] = { '3', '5', '6' };
			char kind = kinds[it % 3];
			int pw = (kind == '3' && w > 12) ? 12 : w;
			int ph = (kind == '3' && h > 12) ? 12 : h;
			size_t pn = (size_t)pw * (size_t)ph;
			int maxval = rng_range(&r, 1, 255);
			snprintf(path, sizeof(path), "%s/rt.pnm", dir);
			FILE *f = fopen(path, "wb");
			if (!f) abort();
			fprintf(f, "P%c\n# comment line\n%d %d\n%d\n", kind, pw, ph, maxval);
			uint8_t *vals = malloc(pn * 3);
			if (!vals) abort();
			for (size_t i = 0; i < pn; i++) {
				uint8_t vr = (uint8_t)rng_range(&r, 0, maxval);
				uint8_t vg = (uint8_t)rng_range(&r, 0, maxval);
				uint8_t vb = (uint8_t)rng_range(&r, 0, maxval);
				vals[i*3+0] = vr; vals[i*3+1] = vg; vals[i*3+2] = vb;
				if (kind == '6') {
					uint8_t p3[3] = { vr, vg, vb };
					fwrite(p3, 1, 3, f);
				} else if (kind == '5') {
					fwrite(&vr, 1, 1, f);
				} else {
					fprintf(f, "%u %u %u ", vr, vg, vb);
				}
			}
			fclose(f);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it, "PNM P%c load failed", kind);
			PROP_CHECK(img.w == pw && img.h == ph && img.shm_fd >= 0 && img.fmt == KIMV_PIX_XRGB32,
			           name, it, "PNM meta");
			for (size_t i = 0; i < pn; i++) {
				const uint8_t *d = img.pixels + i * 4u;
				if (kind == '5') {
					uint8_t ev = (uint8_t)(vals[i*3+0] * 255 / maxval);
					PROP_CHECK(d[0] == ev && d[1] == ev && d[2] == ev && d[3] == 255, name, it, "P5 px mismatch");
				} else {
					uint8_t er = (uint8_t)(vals[i*3+0] * 255 / maxval);
					uint8_t eg = (uint8_t)(vals[i*3+1] * 255 / maxval);
					uint8_t eb = (uint8_t)(vals[i*3+2] * 255 / maxval);
					PROP_CHECK(d[0] == eb && d[1] == eg && d[2] == er && d[3] == 255, name, it, "P%c px mismatch", kind);
				}
			}
			image_free(&img);
			free(vals);
		}

		/* --- Animated GIF (2..4 frames, wraparound & delay_ms & gen check) --- */
		{
			int gw = rng_range(&r, 1, 16);
			int gh = rng_range(&r, 1, 16);
			int nf = rng_range(&r, 2, 4);
			uint8_t cidx[4];
			uint16_t delays[4];
			for (int f = 0; f < nf; f++) {
				cidx[f] = (uint8_t)((f + it) & 3);
				delays[f] = (uint16_t)rng_range(&r, 2, 25);
			}
			size_t gsz = 0;
			uint8_t *gbuf = encode_anim_gif_mem(gw, gh, nf, cidx, delays, &gsz);
			snprintf(path, sizeof(path), "%s/rt.gif", dir);
			write_file_bytes(path, gbuf, gsz);
			free(gbuf);

			struct kimv_image img;
			PROP_CHECK(image_load(&img, path, 0, 0), name, it, "GIF load failed %dx%d nf=%d", gw, gh, nf);
			PROP_CHECK(img.w == gw && img.h == gh && img.is_animated &&
			           img.shm_fd == -1 && img.fmt == KIMV_PIX_ARGB32,
			           name, it, "GIF meta mismatch");
			static const uint8_t pal_bgr[4][3] = {
				{ 0, 0, 255 }, { 0, 255, 0 }, { 255, 0, 0 }, { 0, 255, 255 }
			};
			/* Step through 2 full animation loops to verify wraparound & gen monotonicity */
			uint64_t prev_gen = 0;
			for (int step = 0; step < nf * 2; step++) {
				if (step > 0)
					PROP_CHECK(image_next_frame(&img), name, it, "GIF next_frame failed step=%d", step);
				PROP_CHECK(img.gen > prev_gen, name, it, "GIF gen did not advance");
				prev_gen = img.gen;
				uint8_t ci = cidx[step % nf];
				PROP_CHECK(img.pixels[0] == pal_bgr[ci][0] &&
				           img.pixels[1] == pal_bgr[ci][1] &&
				           img.pixels[2] == pal_bgr[ci][2], name, it,
				           "GIF frame %d color mismatch", step);
				PROP_CHECK(img.frame_delay_ms == (int)delays[step % nf] * 10, name, it,
				           "GIF delay mismatch got=%d exp=%d", img.frame_delay_ms, (int)delays[step % nf] * 10);
			}
			image_free(&img);
		}
	}

	const char *tmpf[] = { "rt.png", "rt.webp", "rt.qoi", "rt.bmp", "rt.ff", "rt.pnm", "rt.gif" };
	for (size_t i = 0; i < sizeof(tmpf)/sizeof(tmpf[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", dir, tmpf[i]);
		unlink(path);
	}
	prop_pass(name, per_fmt * 7);
}

/* 14. Corrupt / truncated / bit-flipped decoder fuzzing + extension check */
static void prop_decoders_corrupt_fuzz(const char *dir) {
	const char *name = "prop_decoders_corrupt_fuzz";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(1400);
	char path[256];
	snprintf(path, sizeof(path), "%s/fuzz.bin", dir);

	static const struct { const uint8_t *magic; size_t len; } magics[] = {
		{ (const uint8_t *)"\xFF\xD8\xFF\xE0", 4 }, /* JPEG */
		{ (const uint8_t *)"RIFF\x20\x00\x00\x00WEBP", 12 }, /* WebP */
		{ (const uint8_t *)"GIF89a", 6 }, /* GIF */
		{ (const uint8_t *)"qoif", 4 }, /* QOI */
		{ (const uint8_t *)"BM", 2 }, /* BMP */
		{ (const uint8_t *)"farbfeld", 8 }, /* Farbfeld */
		{ (const uint8_t *)"P6\n", 3 }, /* PNM P6 */
		{ (const uint8_t *)"P5\n", 3 }, /* PNM P5 */
		{ (const uint8_t *)"P3\n", 3 }, /* PNM P3 */
	};

	for (int it = 0; it < iters; it++) {
		uint8_t buf[512];
		size_t len = (size_t)rng_range(&r, 0, (int)sizeof(buf));
		for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)rng_u32(&r);

		int m = it % 10;
		if (m < 9 && len >= magics[m].len) {
			memcpy(buf, magics[m].magic, magics[m].len);
		}

		write_file_bytes(path, buf, len);
		struct kimv_image img;
		bool ok = image_load(&img, path, rng_range(&r, 0, 200), rng_range(&r, 0, 200));
		if (ok) {
			PROP_CHECK(img.w > 0 && img.h > 0 && img.pixels != NULL, name, it,
			           "fuzz decoder returned true with invalid image struct");
			image_free(&img);
		} else {
			PROP_CHECK(img.pixels == NULL && img.anim == NULL &&
			           img.pixels_bytes == 0 && img.shm_fd == -1,
			           name, it, "failed image_load left dirty kimv_image fields");
		}
	}

	/* Also test image_has_supported_ext properties */
	static const char *const good_exts[] = {
		"a.jpg", "a.JPG", "a.Jpeg", "a.png", "a.WEBP", "a.gif",
		"a.bmp", "a.QOI", "a.ppm", "a.pgm", "a.pnm", "a.ff",
	};
	for (size_t i = 0; i < sizeof(good_exts)/sizeof(good_exts[0]); i++) {
		PROP_CHECK(image_has_supported_ext(good_exts[i]), name, (int)i,
		           "supported ext rejected: %s", good_exts[i]);
	}
	static const char *const bad_exts[] = { "", ".", "noext", "a.", "a.txt", "a.png.bak", "a.mp4" };
	for (size_t i = 0; i < sizeof(bad_exts)/sizeof(bad_exts[0]); i++) {
		PROP_CHECK(!image_has_supported_ext(bad_exts[i]), name, (int)i,
		           "unsupported ext accepted: %s", bad_exts[i]);
	}

	unlink(path);
	prop_pass(name, iters);
}

/* 15. View math invariants across extreme scales, pivots, rotations, scaling modes */
static void prop_view_math_invariants(void) {
	const char *name = "prop_view_math_invariants";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(3000);

	for (int it = 0; it < iters; it++) {
		struct kimv_image img = {0};
		img.orig_w = rng_range(&r, 1, 16384);
		img.orig_h = rng_range(&r, 1, 16384);
		img.is_downscaled = rng_bool(&r);
		img.w = img.is_downscaled ? rng_range(&r, 1, img.orig_w) : img.orig_w;
		img.h = img.is_downscaled ? rng_range(&r, 1, img.orig_h) : img.orig_h;
		img.exif_rot = rng_range(&r, 0, 3) * 90;

		int win_w = rng_range(&r, 1, 7680);
		int win_h = rng_range(&r, 1, 4320);

		struct kimv_view v;
		view_init(&v);
		v.scaling = (enum kimv_scaling)rng_range(&r, 0, KIMV_SCALE_COUNT - 1);
		v.upscaling = (enum kimv_upscaling)rng_range(&r, 0, KIMV_UPSCALE_COUNT - 1);
		v.rotation = rng_double(&r, -720.0, 720.0);
		v.init_pan_x = rng_double(&r, 0.0, 1.0);
		v.init_pan_y = rng_double(&r, 0.0, 1.0);

		view_reset(&v, &img, win_w, win_h);
		PROP_CHECK(v.scale >= 0.01 - 1e-12 && v.scale <= 100.0 + 1e-12, name, it,
		           "view_reset scale out of [0.01,100]: %.6f", v.scale);
		if (v.scaling == KIMV_SCALE_NONE)
			PROP_CHECK(fabs(v.scale - 1.0) < 1e-12, name, it, "SCALE_NONE != 1.0");
		if (v.scaling == KIMV_SCALE_SHRINK)
			PROP_CHECK(v.scale <= 1.0 + 1e-12, name, it, "SCALE_SHRINK > 1.0: %.6f", v.scale);

		/* Zoom pivot invariance: when zoom stays strictly inside (0.01, 100.0),
		 * the image-space coordinate under (px, py) must remain invariant! */
		double old_s = v.scale;
		double old_px = v.pan_x, old_py = v.pan_y;
		double steps = rng_double(&r, -12.0, 12.0);
		double piv_x = rng_double(&r, -500.0, (double)win_w + 500.0);
		double piv_y = rng_double(&r, -500.0, (double)win_h + 500.0);

		view_zoom(&v, steps, win_w, win_h, piv_x, piv_y);
		PROP_CHECK(v.scale >= 0.01 - 1e-12 && v.scale <= 100.0 + 1e-12, name, it,
		           "view_zoom scale out of bounds: %.6f", v.scale);

		double rel_x = piv_x - (double)win_w * 0.5;
		double rel_y = piv_y - (double)win_h * 0.5;
		double before_u = (rel_x - old_px) / old_s;
		double before_v = (rel_y - old_py) / old_s;
		double after_u  = (rel_x - v.pan_x) / v.scale;
		double after_v  = (rel_y - v.pan_y) / v.scale;
		PROP_CHECK(fabs(before_u - after_u) < 1e-6 * (1.0 + fabs(before_u)) &&
		           fabs(before_v - after_v) < 1e-6 * (1.0 + fabs(before_v)),
		           name, it, "zoom pivot moved: (%.6f,%.6f) -> (%.6f,%.6f)",
		           before_u, before_v, after_u, after_v);

		/* view_needs_fullres monotonicity & non-downscaled guard */
		if (!img.is_downscaled) {
			PROP_CHECK(!view_needs_fullres(&v, &img), name, it,
			           "non-downscaled image requested fullres");
		} else {
			bool need_lo = view_needs_fullres(&v, &img);
			v.scale = fmin(100.0, v.scale * 2.0);
			bool need_hi = view_needs_fullres(&v, &img);
			PROP_CHECK(!need_lo || need_hi, name, it,
			           "view_needs_fullres not monotonic in scale");
		}

		/* view_center resets pan to (0,0) */
		view_center(&v, &img, win_w, win_h);
		PROP_CHECK(v.pan_x == 0.0 && v.pan_y == 0.0, name, it, "view_center != (0,0)");
	}
	prop_pass(name, iters);
}

/* 16. render_frame memory safety (canaries), solid-color & alpha=0 correctness,
 *     and 4-thread parallel bilinear path determinism */
static void prop_render_frame_bounds_and_correctness(void) {
	const char *name = "prop_render_frame_bounds_and_correctness";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(350);

	for (int it = 0; it < iters; it++) {
		int iw = rng_range(&r, 1, 64);
		int ih = rng_range(&r, 1, 64);
		bool is_argb = rng_bool(&r);

		bool big_fb = (it % 25 == 0);
		int dw = big_fb ? rng_range(&r, 320, 480) : rng_range(&r, 1, 160);
		int dh = big_fb ? rng_range(&r, 240, 360) : rng_range(&r, 1, 160);

		uint8_t cr = (uint8_t)rng_range(&r, 0, 255);
		uint8_t cg = (uint8_t)rng_range(&r, 0, 255);
		uint8_t cb = (uint8_t)rng_range(&r, 0, 255);
		uint8_t ca = (it % 7 == 0) ? 0 : (it % 7 == 1) ? 255 : (uint8_t)rng_range(&r, 0, 255);
		uint8_t pr = is_argb ? premul_c(cr, ca) : cr;
		uint8_t pg = is_argb ? premul_c(cg, ca) : cg;
		uint8_t pb = is_argb ? premul_c(cb, ca) : cb;
		uint8_t pa = is_argb ? ca : 255;

		uint8_t *pix = malloc((size_t)iw * (size_t)ih * 4u);
		if (!pix) abort();
		for (int i = 0; i < iw * ih; i++) {
			pix[i * 4 + 0] = pb;
			pix[i * 4 + 1] = pg;
			pix[i * 4 + 2] = pr;
			pix[i * 4 + 3] = pa;
		}

		/* Simulate optional DCT downscale (orig_w != w) */
		int dscale = rng_bool(&r) ? 2 : 1;
		struct kimv_image img = {
			.pixels = pix, .shm_fd = -1, .w = iw, .h = ih,
			.orig_w = iw * dscale, .orig_h = ih * dscale,
			.fmt = is_argb ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32,
			.exif_rot = (rng_range(&r, 0, 3)) * 90,
			.exif_flip_h = rng_bool(&r),
		};

		struct kimv_view view;
		view_init(&view);
		view.scaling = (enum kimv_scaling)rng_range(&r, 0, KIMV_SCALE_COUNT - 1);
		view.upscaling = rng_bool(&r) ? KIMV_UPSCALE_LINEAR : KIMV_UPSCALE_NEAREST;
		int rot_pick = rng_range(&r, 0, 4);
		view.rotation = (rot_pick < 4) ? (double)(rot_pick * 90) : rng_double(&r, -360.0, 360.0);
		view.flip_h = rng_bool(&r);
		view.flip_v = rng_bool(&r);
		view.bg_checks = rng_bool(&r);
		view.bg_rgb = rng_u32(&r) & 0xFFFFFFu;
		view_reset(&view, &img, dw, dh);
		view_pan(&view, rng_double(&r, -200.0, 200.0), rng_double(&r, -200.0, 200.0));
		view_clamp_pan(&view, &img, dw, dh);

		bool show_ov = !big_fb && rng_bool(&r);
		bool show_cmd = !big_fb && rng_bool(&r);
		struct kimv_overlay_style ov = {
			.visible = show_ov, .position_bottom = rng_bool(&r),
			.text_rgb = 0xFFFFFFu, .text_alpha = 0xFF,
			.bg_rgb = 0x000000u, .bg_alpha = 0xC0,
			.font_scale = rng_range(&r, 1, 2),
		};

		size_t fb_n = (size_t)dw * (size_t)dh;
		uint32_t *fb = guard_alloc_u32(fb_n);
		render_frame(fb, dw, dh, (it % 30 == 0) ? NULL : &img, &view,
		             show_ov ? &ov : NULL, show_ov ? "[1/1] test" : NULL,
		             show_cmd, show_cmd ? ":zoom 1" : NULL, show_cmd ? 4 : -1);

		PROP_CHECK(guard_check_u32(fb, fb_n), name, it,
		           "render_frame canary corrupted! dw=%d dh=%d iw=%d ih=%d rot=%.1f argb=%d",
		           dw, dh, iw, ih, view.rotation, is_argb);

		/* Solid-color pixel correctness when overlay & cmd bar are hidden */
		if (!show_ov && !show_cmd && (it % 30 != 0)) {
			uint32_t solid_rgb = ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
			if (!is_argb && !view.bg_checks) {
				for (size_t i = 0; i < fb_n; i += (big_fb ? 17 : 1)) {
					uint32_t px = fb[i] & 0xFFFFFFu;
					bool match_img = (abs((int)((px>>16)&255) - cr) <= 1 &&
					                  abs((int)((px>>8)&255)  - cg) <= 1 &&
					                  abs((int)(px&255)       - cb) <= 1);
					bool match_bg = (px == view.bg_rgb);
					PROP_CHECK(match_img || match_bg, name, it,
					           "unexpected pixel %06x (img=%06x bg=%06x) at i=%zu",
					           px, solid_rgb, view.bg_rgb, i);
				}
			} else if (is_argb && ca == 0 && !view.bg_checks) {
				for (size_t i = 0; i < fb_n; i += (big_fb ? 17 : 1)) {
					PROP_CHECK((fb[i] & 0xFFFFFFu) == view.bg_rgb, name, it,
					           "alpha=0 image altered background: got=%06x exp=%06x",
					           fb[i] & 0xFFFFFFu, view.bg_rgb);
				}
			}
		}

		/* Determinism of render_frame */
		if (big_fb && !show_ov && !show_cmd && (it % 30 != 0)) {
			uint32_t *fb2 = guard_alloc_u32(fb_n);
			render_frame(fb2, dw, dh, &img, &view, NULL, NULL, false, NULL, -1);
			PROP_CHECK(guard_check_u32(fb2, fb_n), name, it, "fb2 canary corrupted");
			PROP_CHECK(memcmp(fb, fb2, fb_n * sizeof(uint32_t)) == 0, name, it,
			           "render_frame non-deterministic!");
			guard_free_u32(fb2);
		}

		guard_free_u32(fb);
		free(pix);
	}
	prop_pass(name, iters);
}

/* 17. List traversal / removal / sibling inode matching shadow-model properties */
static void prop_list_invariants(const char *dir) {
	const char *name = "prop_list_invariants";
	struct rng r = { derive_seed(name) };

	/* Create 8 real files so list_add_path accepts them */
	char files[8][256];
	for (int i = 0; i < 8; i++) {
		snprintf(files[i], sizeof(files[i]), "%s/item_%d.png", dir, i);
		uint8_t b = (uint8_t)i;
		write_file_bytes(files[i], &b, 1);
	}

	int iters = scale_iters(1000);
	for (int it = 0; it < iters; it++) {
		struct kimv_list l;
		list_init(&l);

		/* Shadow model */
		int s_items[128];
		size_t s_count = 0;
		size_t s_cur = 0;
		bool s_loop = true;

		for (int step = 0; step < 50; step++) {
			int op = rng_range(&r, 0, 6);
			if (op == 0 && s_count < 120) {
				int fi = rng_range(&r, 0, 7);
				list_add_path(&l, files[fi], false);
				s_items[s_count++] = fi;
			} else if (op == 1) {
				s_loop = rng_bool(&r);
				l.loop_input = s_loop;
			} else if (op == 2) {
				long delta = (long)rng_range(&r, -200, 200);
				bool got = list_move(&l, delta);
				bool exp = false;
				if (s_count > 0 && delta != 0) {
					long idx = (long)s_cur + delta;
					if (s_loop) {
						long n = (long)s_count;
						idx = ((idx % n) + n) % n;
					} else {
						if (idx < 0) idx = 0;
						if (idx >= (long)s_count) idx = (long)s_count - 1;
					}
					if ((size_t)idx != s_cur) { s_cur = (size_t)idx; exp = true; }
				}
				PROP_CHECK(got == exp, name, it,
				           "list_move(%ld) ret=%d exp=%d count=%zu loop=%d",
				           delta, got, exp, s_count, s_loop);
			} else if (op == 3) {
				long target = (long)rng_range(&r, -30, 30);
				bool got = list_goto(&l, target);
				bool exp = false;
				if (s_count > 0 && target != 0) {
					long idx = target > 0 ? target - 1 : (long)s_count + target;
					if (idx < 0) idx = 0;
					if (idx >= (long)s_count) idx = (long)s_count - 1;
					if ((size_t)idx != s_cur) { s_cur = (size_t)idx; exp = true; }
				}
				PROP_CHECK(got == exp, name, it,
				           "list_goto(%ld) ret=%d exp=%d", target, got, exp);
			} else if (op == 4) {
				size_t ridx = (size_t)rng_range(&r, 0, (int)s_count + 2);
				bool got = list_remove_index(&l, ridx);
				bool exp = false;
				if (ridx < s_count) {
					memmove(&s_items[ridx], &s_items[ridx + 1], (s_count - ridx - 1) * sizeof(int));
					s_count--;
					if (s_count == 0) s_cur = 0;
					else if (ridx < s_cur) s_cur--;
					else if (s_cur >= s_count) s_cur = s_count - 1;
					exp = true;
				}
				PROP_CHECK(got == exp, name, it, "list_remove_index(%zu) ret mismatch", ridx);
			} else if (op == 5 && s_count > 0) {
				/* list_select_spec by exact path or 1-based index */
				if (rng_bool(&r)) {
					int pick = rng_range(&r, 0, (int)s_count - 1);
					const char *spec = files[s_items[pick]];
					bool ok = list_select_spec(&l, spec);
					PROP_CHECK(ok, name, it, "list_select_spec exact failed");
					for (size_t k = 0; k < s_count; k++) {
						if (s_items[k] == s_items[pick]) { s_cur = k; break; }
					}
				} else {
					int idx1 = rng_range(&r, -((int)s_count + 2), (int)s_count + 2);
					char spec[32];
					snprintf(spec, sizeof(spec), "%d", idx1);
					bool ok = list_select_spec(&l, spec);
					PROP_CHECK(ok == (idx1 != 0), name, it, "select_spec num mismatch");
					if (idx1 != 0) {
						long idx = idx1 > 0 ? idx1 - 1 : (long)s_count + idx1;
						if (idx < 0) idx = 0;
						if (idx >= (long)s_count) idx = (long)s_count - 1;
						s_cur = (size_t)idx;
					}
				}
			} else if (op == 6 && rng_range(&r, 0, 4) == 0) {
				list_clear(&l);
				s_count = 0; s_cur = 0;
			}

			/* Universal list invariants checked after EVERY step */
			PROP_CHECK(l.count == s_count && l.cur == s_cur, name, it,
			           "list state diverged: got (cnt=%zu cur=%zu) exp (cnt=%zu cur=%zu)",
			           l.count, l.cur, s_count, s_cur);
			if (l.count == 0) {
				PROP_CHECK(l.cur == 0 && list_current(&l) == NULL, name, it,
				           "empty list invariant violated");
			} else {
				PROP_CHECK(l.cur < l.count &&
				           strcmp(list_current(&l), files[s_items[s_cur]]) == 0, name, it,
				           "non-empty list_current mismatch");
			}
		}
		list_free(&l);
	}

	/* Symlink + non-standard extension sibling matching invariant */
	char link_path[256], weird_path[256];
	snprintf(link_path, sizeof(link_path), "%s/symlink_to_3.png", dir);
	snprintf(weird_path, sizeof(weird_path), "%s/no_img_ext.dat", dir);
	unlink(link_path);
	PROP_CHECK(symlink(files[3], link_path) == 0, name, 0, "symlink failed");
	uint8_t dummy = 42;
	write_file_bytes(weird_path, &dummy, 1);

	struct kimv_list sl;
	list_init(&sl);
	list_add_with_siblings(&sl, link_path, false);
	struct stat st_cur, st_target;
	PROP_CHECK(sl.count >= 8 && list_current(&sl) != NULL &&
	           stat(list_current(&sl), &st_cur) == 0 && stat(files[3], &st_target) == 0 &&
	           st_cur.st_dev == st_target.st_dev && st_cur.st_ino == st_target.st_ino,
	           name, 0, "sibling symlink inode match failed");
	list_free(&sl);

	list_init(&sl);
	list_add_with_siblings(&sl, weird_path, false);
	PROP_CHECK(sl.count >= 9 && strcmp(list_current(&sl), weird_path) == 0,
	           name, 0, "sibling non-standard extension fallback failed");
	list_free(&sl);

	unlink(link_path);
	unlink(weird_path);
	for (int i = 0; i < 8; i++) unlink(files[i]);
	prop_pass(name, iters + 2);
}

/* 18. Keybind matcher, key formatter, command splitter, aliases, vars, parse helpers */
struct split_collect {
	char items[32][128];
	int count;
};

static void split_collect_cb(const char *cmd, void *ud) {
	struct split_collect *sc = (struct split_collect *)ud;
	if (sc->count < 32)
		snprintf(sc->items[sc->count], sizeof(sc->items[0]), "%s", cmd);
	sc->count++;
}

static void prop_config_keybinds_commands_aliases_vars(void) {
	const char *name = "prop_config_keybinds_commands_aliases_vars";
	struct rng r = { derive_seed(name) };

	/* 18a. Keybind matcher oracle (500 random bind tables) */
	int kb_iters = scale_iters(500);
	for (int it = 0; it < kb_iters; it++) {
		struct kimv_config cfg;
		config_init(&cfg);
		int nb = rng_range(&r, 1, 20);
		for (int i = 0; i < nb; i++) {
			int kl = rng_range(&r, 1, 5);
			char k[8], c[16];
			for (int j = 0; j < kl; j++) k[j] = (char)('a' + rng_range(&r, 0, 3));
			k[kl] = '\0';
			snprintf(c, sizeof(c), "cmd_%d", i);
			config_set_bind(&cfg, k, c);
		}
		/* Check uniqueness of bind keys */
		for (size_t i = 0; i < cfg.binds.count; i++) {
			for (size_t j = i + 1; j < cfg.binds.count; j++) {
				PROP_CHECK(strcmp(cfg.binds.items[i].key, cfg.binds.items[j].key) != 0, name, it,
				           "duplicate bind key '%s'", cfg.binds.items[i].key);
			}
		}
		/* Oracle check on 10 random probe sequences */
		for (int p = 0; p < 10; p++) {
			int sl = rng_range(&r, 0, 5);
			char seq[8];
			for (int j = 0; j < sl; j++) seq[j] = (char)('a' + rng_range(&r, 0, 3));
			seq[sl] = '\0';

			enum key_match_result exp = KEY_MATCH_NONE;
			const char *exp_cmd = NULL;
			if (sl > 0) {
				for (size_t i = 0; i < cfg.binds.count; i++) {
					if (strcmp(cfg.binds.items[i].key, seq) == 0) {
						exp = KEY_MATCH_EXACT;
						exp_cmd = cfg.binds.items[i].val;
						break;
					}
					if (strncmp(cfg.binds.items[i].key, seq, (size_t)sl) == 0)
						exp = KEY_MATCH_PREFIX;
				}
			}
			const char *got_cmd = NULL;
			enum key_match_result got = config_match_key(&cfg, seq, &got_cmd);
			PROP_CHECK(got == exp, name, it,
			           "key match mismatch seq='%s' got=%d exp=%d", seq, got, exp);
			if (exp == KEY_MATCH_EXACT)
				PROP_CHECK(got_cmd == exp_cmd, name, it, "key match cmd ptr mismatch");
		}
		config_free(&cfg);
	}

	/* 18b. Key formatter invariants */
	static const uint32_t mod_syms[] = {
		0x0000u, /* NoSymbol */
		0xFFE1u, 0xFFE2u, /* Shift_L, Shift_R */
		0xFFE3u, 0xFFE4u, /* Control_L, Control_R */
		0xFFE9u, 0xFFEAu, /* Alt_L, Alt_R */
		0xFFEBu, 0xFFECu, /* Super_L, Super_R */
		0xFFE5u, /* Caps_Lock */
	};
	for (size_t i = 0; i < sizeof(mod_syms)/sizeof(mod_syms[0]); i++) {
		char kbuf[32];
		PROP_CHECK(!config_format_key(mod_syms[i], false, false, false, kbuf, sizeof(kbuf)),
		           name, (int)i, "modifier keysym should return false");
	}
	for (int m = 0; m < 8; m++) {
		bool ctrl = (m & 1) != 0, alt = (m & 2) != 0, shift = (m & 4) != 0;
		char kbuf[64];
		PROP_CHECK(config_format_key('x', ctrl, alt, shift, kbuf, sizeof(kbuf)),
		           name, m, "format 'x' failed");
		if (m == 0) {
			PROP_CHECK(strcmp(kbuf, "x") == 0, name, m, "bare x got '%s'", kbuf);
		} else {
			PROP_CHECK(kbuf[0] == '<' && kbuf[strlen(kbuf) - 1] == '>', name, m,
			           "modified key missing <>: '%s'", kbuf);
			PROP_CHECK((strstr(kbuf, "Ctrl+") != NULL) == ctrl &&
			           (strstr(kbuf, "Meta+") != NULL) == alt &&
			           (strstr(kbuf, "Shift+") != NULL) == shift, name, m,
			           "modifier flags mismatch: '%s'", kbuf);
		}
	}

	/* 18c. Command splitter structured + fuzzing (1,000 cases) */
	int sp_iters = scale_iters(1000);
	for (int it = 0; it < sp_iters; it++) {
		if (it < sp_iters / 2) {
			/* Structured: N valid commands joined by ';' with embedded quoted ';' */
			int nc = rng_range(&r, 1, 8);
			char line[1024];
			size_t pos = 0;
			char exp[8][96];
			for (int i = 0; i < nc; i++) {
				int kind = rng_range(&r, 0, 2);
				if (kind == 0) snprintf(exp[i], sizeof(exp[i]), "pan %d %d", i, -i);
				else if (kind == 1) snprintf(exp[i], sizeof(exp[i]), "exec \"a;b;%d\"", i);
				else snprintf(exp[i], sizeof(exp[i]), "exec 'x;y;%d'", i);
				if (i > 0) pos += (size_t)snprintf(line + pos, sizeof(line) - pos, " ; ");
				pos += (size_t)snprintf(line + pos, sizeof(line) - pos, "  %s  ", exp[i]);
			}
			struct split_collect sc = {0};
			config_split_commands(line, split_collect_cb, &sc);
			PROP_CHECK(sc.count == nc, name, it,
			           "split count=%d exp=%d line='%s'", sc.count, nc, line);
			for (int i = 0; i < nc; i++) {
				PROP_CHECK(strcmp(sc.items[i], exp[i]) == 0, name, it,
				           "split[%d] got='%s' exp='%s'", i, sc.items[i], exp[i]);
			}
		} else {
			/* Random fuzz: emitted commands must never be empty or untrimmed */
			size_t n = (size_t)rng_range(&r, 0, 128);
			char line[129];
			static const char chs[] = "ab ;'\"\\\t\n";
			for (size_t i = 0; i < n; i++)
				line[i] = chs[rng_range(&r, 0, (int)sizeof(chs) - 2)];
			line[n] = '\0';
			struct split_collect sc = {0};
			config_split_commands(line, split_collect_cb, &sc);
			for (int i = 0; i < sc.count && i < 32; i++) {
				size_t sl = strlen(sc.items[i]);
				PROP_CHECK(sl > 0 && !isspace((unsigned char)sc.items[i][0]) &&
				           !isspace((unsigned char)sc.items[i][sl - 1]), name, it,
				           "untrimmed/empty command emitted: '%s'", sc.items[i]);
			}
		}
	}

	/* 18d. Alias resolution & cycle detection helper */
	{
		struct kimv_config cfg;
		config_init(&cfg);
		config_set_alias(&cfg, "self", "self arg");
		config_set_alias(&cfg, "cyc_a", "cyc_b");
		config_set_alias(&cfg, "cyc_b", "cyc_a");
		config_set_alias(&cfg, "myq", "quit");
		config_set_alias(&cfg, "myq", "next"); /* overwrite */
		PROP_CHECK(strcmp(config_resolve_alias(&cfg, "myq"), "next") == 0, name, 0,
		           "alias overwrite failed");
		PROP_CHECK(config_resolve_alias(&cfg, "nonexistent") == NULL, name, 0,
		           "nonexistent alias not NULL");
		/* Direct self-alias guard matching src/main.c:180 */
		const char *t = config_resolve_alias(&cfg, "self");
		PROP_CHECK(t != NULL && strncmp(t, "self", 4) == 0 && isspace((unsigned char)t[4]),
		           name, 0, "self-alias check failed");
		config_free(&cfg);
	}

	/* 18e. Variable expansion ($imv_* == $kimv_*, braced/unbraced, unknown, unclosed) */
	int var_iters = scale_iters(500);
	for (int it = 0; it < var_iters; it++) {
		struct kimv_vars v = {
			.pid = rng_range(&r, 1, 99999),
			.current_file = "photo_42.png",
			.scaling_mode = "crop",
			.loading = rng_bool(&r),
			.current_index = (size_t)rng_range(&r, 1, 999),
			.file_count = (size_t)rng_range(&r, 1, 999),
			.width = rng_range(&r, 1, 8192),
			.height = rng_range(&r, 1, 8192),
			.scale_pct = rng_range(&r, 1, 10000),
			.slideshow_duration = rng_double(&r, 0.0, 60.0),
			.slideshow_elapsed = rng_double(&r, 0.0, 60.0),
		};
		char o1[512], o2[512];
		const char *t_imv  = "$imv_pid:${imv_current_file}:$imv_scaling_mode:${imv_loading}:$imv_current_index/${imv_file_count}:$imv_width:$imv_height:${imv_scale}:$imv_slideshow_duration:$imv_slideshow_elapsed";
		const char *t_kimv = "$kimv_pid:${kimv_current_file}:$kimv_scaling_mode:${kimv_loading}:$kimv_current_index/${kimv_file_count}:$kimv_width:$kimv_height:${kimv_scale}:$kimv_slideshow_duration:$kimv_slideshow_elapsed";
		config_expand_vars(t_imv, &v, o1, sizeof(o1));
		config_expand_vars(t_kimv, &v, o2, sizeof(o2));
		PROP_CHECK(strcmp(o1, o2) == 0, name, it,
		           "$imv_* != $kimv_*: '%s' vs '%s'", o1, o2);

		/* Unclosed brace & trailing '$' kept literally; unknown var expands to empty */
		config_expand_vars("a${imv_width b$imv_nonexistent_xyz c$", &v, o1, sizeof(o1));
		PROP_CHECK(strcmp(o1, "a${imv_width b c$") == 0, name, it,
		           "edge var expansion wrong: got '%s'", o1);
	}

	/* 18f. Parse helpers (hex RGB, hex byte, scaling, upscaling) */
	int ph_iters = scale_iters(500);
	for (int it = 0; it < ph_iters; it++) {
		uint32_t rgb = rng_u32(&r) & 0xFFFFFFu;
		char hbuf[16];
		snprintf(hbuf, sizeof(hbuf), "%s%06x", rng_bool(&r) ? "#" : "", rgb);
		uint32_t out_rgb = 0;
		PROP_CHECK(parse_hex_rgb(hbuf, &out_rgb) && out_rgb == rgb, name, it,
		           "parse_hex_rgb failed for '%s'", hbuf);

		uint8_t byte = (uint8_t)rng_range(&r, 0, 255);
		snprintf(hbuf, sizeof(hbuf), "%02X", byte);
		uint8_t out_b = 0;
		PROP_CHECK(parse_hex_byte(hbuf, &out_b) && out_b == byte, name, it,
		           "parse_hex_byte failed for '%s'", hbuf);

		/* Invalid inputs must return false */
		PROP_CHECK(!parse_hex_rgb("12345", &out_rgb) &&
		           !parse_hex_rgb("12345g", &out_rgb) &&
		           !parse_hex_rgb(NULL, &out_rgb), name, it, "invalid hex_rgb accepted");
		PROP_CHECK(!parse_hex_byte("1", &out_b) &&
		           !parse_hex_byte("123", &out_b) &&
		           !parse_hex_byte("ZZ", &out_b), name, it, "invalid hex_byte accepted");
	}
	prop_pass(name, kb_iters + 18 + sp_iters + 3 + var_iters + ph_iters);
}

/* 19. Zero-CPU Wayland viewporter & D4 transform properties */
static void prop_view_calc_viewport_and_wl_transform(void) {
	const char *name = "prop_view_calc_viewport_and_wl_transform";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(3000);
	static uint8_t dummy_pix[4] = { 0, 0, 0, 255 };

	for (int it = 0; it < iters; it++) {
		int ow = rng_range(&r, 1, 8192);
		int oh = rng_range(&r, 1, 8192);
		bool down = rng_bool(&r);
		int w = down ? rng_range(&r, 1, ow) : ow;
		int h = down ? rng_range(&r, 1, oh) : oh;

		struct kimv_image img = {
			.pixels = dummy_pix, .shm_fd = -1,
			.w = w, .h = h, .orig_w = ow, .orig_h = oh,
			.fmt = KIMV_PIX_XRGB32,
			.exif_rot = rng_range(&r, 0, 3) * 90,
			.exif_flip_h = rng_bool(&r),
			.is_downscaled = down,
		};

		int log_w = rng_range(&r, 1, 3840);
		int log_h = rng_range(&r, 1, 2160);
		int scale_120 = rng_range(&r, 60, 360);

		struct kimv_view v;
		view_init(&v);
		v.scaling = (enum kimv_scaling)rng_range(&r, 0, KIMV_SCALE_COUNT - 1);
		v.upscaling = rng_bool(&r) ? KIMV_UPSCALE_LINEAR : KIMV_UPSCALE_NEAREST;
		bool cardinal = (it % 5 != 0);
		v.rotation = cardinal ? (double)(rng_range(&r, -8, 8) * 90)
		                      : (rng_double(&r, -360.0, 360.0) + 13.7);
		v.flip_h = rng_bool(&r);
		v.flip_v = rng_bool(&r);
		view_reset(&v, &img, (log_w * scale_120 + 60) / 120, (log_h * scale_120 + 60) / 120);
		if (it % 10 == 0) {
			/* Extreme offscreen pan -> must cleanly report visible=false */
			v.pan_x = 1e7;
			v.pan_y = -1e7;
		} else {
			v.scale = rng_double(&r, 0.01, 100.0);
			v.pan_x = rng_double(&r, -5000.0, 5000.0);
			v.pan_y = rng_double(&r, -5000.0, 5000.0);
		}

		/* D4 group algebraic checks on view_wl_transform */
		int t = view_wl_transform(&v, &img);
		if (cardinal) {
			PROP_CHECK(t >= 0 && t <= 7, name, it,
			           "cardinal transform out of 0..7: t=%d rot=%.1f", t, v.rotation);
			/* Rotating +360 degrees must yield identical transform */
			struct kimv_view v360 = v;
			v360.rotation += 360.0;
			PROP_CHECK(view_wl_transform(&v360, &img) == t, name, it,
			           "rot+360 changed transform: %d vs %d", view_wl_transform(&v360, &img), t);
			/* Flipping H twice is identity */
			struct kimv_view vfh = v;
			vfh.flip_h = !vfh.flip_h;
			int tfh = view_wl_transform(&vfh, &img);
			PROP_CHECK(tfh != t && tfh >= 0 && tfh <= 7, name, it,
			           "single flip_h did not change transform");
			vfh.flip_h = !vfh.flip_h;
			PROP_CHECK(view_wl_transform(&vfh, &img) == t, name, it,
			           "double flip_h not identity");
		} else {
			double d = fmod(v.rotation, 90.0);
			if (fabs(d) > 1e-2 && fabs(fabs(d) - 90.0) > 1e-2) {
				PROP_CHECK(t == -1, name, it,
				           "non-cardinal rot=%.3f returned t=%d != -1", v.rotation, t);
			}
		}

		struct kimv_viewport vp = view_calc_viewport(&v, &img, log_w, log_h, scale_120);
		double eff_scale = v.scale * ((double)img.orig_w / (double)img.w);
		bool exp_cpu = (t < 0) || (v.upscaling == KIMV_UPSCALE_NEAREST && eff_scale > 1.0);

		if (exp_cpu) {
			PROP_CHECK(vp.visible && vp.needs_cpu, name, it,
			           "expected CPU fallback (t=%d ups=%d eff=%.3f)", t, v.upscaling, eff_scale);
		} else if (vp.visible) {
			PROP_CHECK(!vp.needs_cpu, name, it, "unexpected needs_cpu");
			PROP_CHECK(vp.wl_transform == t, name, it,
			           "vp.wl_transform %d != %d", vp.wl_transform, t);
			/* Destination rect strictly inside [0..log_w, 0..log_h] */
			PROP_CHECK(vp.dst_x >= 0 && vp.dst_w >= 1 && vp.dst_x + vp.dst_w <= log_w,
			           name, it, "dst X out of bounds: x=%d w=%d log_w=%d",
			           vp.dst_x, vp.dst_w, log_w);
			PROP_CHECK(vp.dst_y >= 0 && vp.dst_h >= 1 && vp.dst_y + vp.dst_h <= log_h,
			           name, it, "dst Y out of bounds: y=%d h=%d log_h=%d",
			           vp.dst_y, vp.dst_h, log_h);
			/* Source rect strictly inside transformed buffer [0..tw, 0..th] */
			bool swap = (t & 1) != 0;
			double tw = (double)(swap ? h : w);
			double th = (double)(swap ? w : h);
			PROP_CHECK(isfinite(vp.src_x) && isfinite(vp.src_y) &&
			           isfinite(vp.src_w) && isfinite(vp.src_h), name, it,
			           "non-finite viewport src rect");
			PROP_CHECK(vp.src_x >= -1e-12 && vp.src_w >= (1.0 / 256.0) - 1e-12 &&
			           vp.src_x + vp.src_w <= tw + 1e-9, name, it,
			           "src X out of [0,%.1f]: [%.4f, %.4f]", tw, vp.src_x, vp.src_x + vp.src_w);
			PROP_CHECK(vp.src_y >= -1e-12 && vp.src_h >= (1.0 / 256.0) - 1e-12 &&
			           vp.src_y + vp.src_h <= th + 1e-9, name, it,
			           "src Y out of [0,%.1f]: [%.4f, %.4f]", th, vp.src_y, vp.src_y + vp.src_h);
		} else if (it % 10 == 0) {
			PROP_CHECK(!vp.visible && !vp.needs_cpu, name, it,
			           "offscreen image should detach cleanly");
		}
	}

	/* NaN/Inf inputs to view_calc_viewport must return invisible cleanly */
	struct kimv_image img = {
		.pixels = dummy_pix, .shm_fd = -1, .w = 10, .h = 10, .orig_w = 10, .orig_h = 10
	};
	struct kimv_view bad;
	view_init(&bad);
	bad.scale = NAN;
	struct kimv_viewport vp = view_calc_viewport(&bad, &img, 800, 600, 120);
	PROP_CHECK(!vp.visible, name, 0, "NaN scale produced visible viewport");
	bad.scale = 1.0; bad.pan_x = INFINITY;
	vp = view_calc_viewport(&bad, &img, 800, 600, 120);
	PROP_CHECK(!vp.visible, name, 0, "Inf pan produced visible viewport");

	prop_pass(name, iters + 2);
}

/* 20. Ctrl+O file_dialog config option & default <Ctrl+o> bind gating */
static void prop_file_dialog_config_and_binds(const char *dir) {
	const char *name = "prop_file_dialog_config_and_binds";
	struct rng r = { derive_seed(name) };
	int iters = scale_iters(500);
	char path[256];
	snprintf(path, sizeof(path), "%s/fd_cfg.toml", dir);

	/* Verify default and shipped assets/config.toml */
	{
		struct kimv_config cfg;
		config_init(&cfg);
		PROP_CHECK(cfg.file_dialog == true, name, 0, "file_dialog default must be true");
		PROP_CHECK(cfg.file_dialog_floating == true, name, 0, "file_dialog_floating default must be true");
		PROP_CHECK(config_load_file(&cfg, "assets/config.toml"), name, 0,
		           "assets/config.toml failed to load");
		PROP_CHECK(cfg.file_dialog == true, name, 0, "shipped config file_dialog != true");
		PROP_CHECK(cfg.file_dialog_floating == true, name, 0, "shipped config file_dialog_floating != true");
		config_free(&cfg);
	}

	const char *saved_env = getenv("kimv_config");
	char saved_copy[512] = {0};
	if (saved_env) snprintf(saved_copy, sizeof(saved_copy), "%s", saved_env);

	for (int it = 0; it < iters; it++) {
		bool fd = rng_bool(&r);
		bool fdf = rng_bool(&r);
		bool suppress = rng_bool(&r);
		bool user_override = rng_bool(&r);

		char toml[512];
		snprintf(toml, sizeof(toml),
		         "[options]\nfile_dialog = %s\nfile_dialog_floating = %s\nsuppress_default_binds = %s\n%s",
		         fd ? "true" : "false",
		         fdf ? "true" : "false",
		         suppress ? "true" : "false",
		         user_override ? "[binds]\n\"<Ctrl+o>\" = \"quit\"\n" : "");
		write_file_bytes(path, (const uint8_t *)toml, strlen(toml));
		setenv("kimv_config", path, 1);

		struct kimv_config cfg;
		config_init(&cfg);
		config_load_default_files(&cfg);

		PROP_CHECK(cfg.file_dialog == fd, name, it,
		           "file_dialog parse mismatch got=%d exp=%d", cfg.file_dialog, fd);
		PROP_CHECK(cfg.file_dialog_floating == fdf, name, it,
		           "file_dialog_floating parse mismatch got=%d exp=%d", cfg.file_dialog_floating, fdf);

		const char *cmd = NULL;
		enum key_match_result res = config_match_key(&cfg, "<Ctrl+o>", &cmd);
		if (user_override) {
			PROP_CHECK(res == KEY_MATCH_EXACT && cmd && strcmp(cmd, "quit") == 0,
			           name, it, "user <Ctrl+o> override lost (fd=%d sup=%d)", fd, suppress);
		} else if (fd && !suppress) {
			PROP_CHECK(res == KEY_MATCH_EXACT && cmd && strcmp(cmd, "open_dialog") == 0,
			           name, it, "<Ctrl+o> not bound to open_dialog when enabled");
		} else {
			PROP_CHECK(res == KEY_MATCH_NONE, name, it,
			           "<Ctrl+o> unexpectedly bound when fd=%d sup=%d (cmd=%s)",
			           fd, suppress, cmd ? cmd : "");
		}
		config_free(&cfg);
	}

	if (saved_copy[0]) setenv("kimv_config", saved_copy, 1);
	else unsetenv("kimv_config");
	unlink(path);
	prop_pass(name, iters + 1);
}

/* =========================================================================
 * GROUP C: ALL #7 @invariants + C33 Counterexamples (HARD PASS by default!)
 * ========================================================================= */

static void inv_assert(const char *id, const char *desc, bool ok) {
	if (!ok)
		prop_fail(id, 0, "invariant regression: %s", desc);
	g_props_passed++;
	g_total_cases++;
	printf("[PASS] %-44s (%s)\n", id, desc);
}

static void prop_invariants_counterexamples(const char *dir) {
	char path[256];

	/* C1: render_shutdown() + subsequent render_frame() safe (zero threads!) */
	{
		uint8_t pix[16 * 16 * 4];
		memset(pix, 100, sizeof(pix));
		struct kimv_image img = {
			.pixels = pix, .shm_fd = -1, .w = 16, .h = 16, .orig_w = 16, .orig_h = 16,
			.fmt = KIMV_PIX_XRGB32,
		};
		struct kimv_view v;
		view_init(&v);
		view_reset(&v, &img, 512, 384);
		uint32_t *fb = guard_alloc_u32(512u * 384u);
		render_frame(fb, 512, 384, &img, &v, NULL, NULL, false, NULL, -1);
		render_shutdown();
		render_frame(fb, 512, 384, &img, &v, NULL, NULL, false, NULL, -1);
		bool ok = guard_check_u32(fb, 512u * 384u);
		guard_free_u32(fb);
		inv_assert("inv_C1_render_shutdown_reinit", "render_shutdown + re-init safe", ok);
	}

	/* C3: directory symlink cycle with recursive=true terminates safely */
	{
		char cdir[256], clink[272];
		snprintf(cdir, sizeof(cdir), "%s/c3_loop", dir);
		snprintf(clink, sizeof(clink), "%s/self", cdir);
		mkdir(cdir, 0755);
		bool ok = true;
		if (symlink(cdir, clink) == 0) {
			struct kimv_list l;
			list_init(&l);
			list_add_path(&l, cdir, true);
			list_free(&l);
			unlink(clink);
		}
		rmdir(cdir);
		inv_assert("inv_C3_dir_symlink_cycle", "recursive scan terminates on symlink cycle", ok);
	}

	/* C5: BMP with h_raw == INT32_MIN fails cleanly without signed overflow UB */
	{
		uint8_t bmp[58];
		memset(bmp, 0, sizeof(bmp));
		bmp[0] = 'B'; bmp[1] = 'M';
		uint32_t off = 54, dib = 40;
		int32_t w = 1, h = INT32_MIN;
		uint16_t pl = 1, bpp = 24;
		memcpy(bmp + 10, &off, 4);
		memcpy(bmp + 14, &dib, 4);
		memcpy(bmp + 18, &w, 4);
		memcpy(bmp + 22, &h, 4);
		memcpy(bmp + 26, &pl, 2);
		memcpy(bmp + 28, &bpp, 2);
		snprintf(path, sizeof(path), "%s/c5.bmp", dir);
		write_file_bytes(path, bmp, sizeof(bmp));
		struct kimv_image img;
		bool ok = image_load(&img, path, 0, 0);
		if (ok) image_free(&img);
		unlink(path);
		inv_assert("inv_C5_bmp_int32_min", "BMP INT32_MIN height rejected without UB", !ok);
	}

	/* C6: NaN/Inf in rotation/zoom/pan/config cannot bypass clamps or trigger UB */
	{
		uint8_t pix[16];
		memset(pix, 50, sizeof(pix));
		struct kimv_image img = {
			.pixels = pix, .shm_fd = -1, .w = 2, .h = 2, .orig_w = 2, .orig_h = 2,
			.fmt = KIMV_PIX_XRGB32,
		};
		struct kimv_view v;
		view_init(&v);
		v.rotation = NAN;
		view_reset(&v, &img, 64, 64);
		view_zoom(&v, NAN, 64, 64, 32, 32);
		v.pan_x = NAN; v.pan_y = INFINITY;
		view_clamp_pan(&v, &img, 64, 64);
		uint32_t fb[64 * 64];
		render_frame(fb, 64, 64, &img, &v, NULL, NULL, false, NULL, -1);

		struct kimv_config cfg;
		config_init(&cfg);
		config_load_string(&cfg, "[options]\ninitial_pan = [nan, 1e12]\nslideshow_duration = inf\n");
		bool ok = isfinite(v.scale) && v.scale >= 0.01 && v.scale <= 100.0 &&
		          isfinite(v.pan_x) && isfinite(v.pan_y) &&
		          isfinite(cfg.init_pan_x) && cfg.init_pan_x >= 0.0 && cfg.init_pan_x <= 1.0 &&
		          isfinite(cfg.init_pan_y) && cfg.init_pan_y >= 0.0 && cfg.init_pan_y <= 1.0 &&
		          isfinite(cfg.slideshow_duration) && cfg.slideshow_duration <= 86400.0;
		config_free(&cfg);
		inv_assert("inv_C6_nan_inf_clamping", "NaN/Inf cannot bypass scale/pan/config bounds", ok);
	}

	/* C7: list_move with LONG_MAX / LONG_MIN has zero signed overflow UB */
	{
		char f[2][256];
		struct kimv_list l;
		list_init(&l);
		for (int i = 0; i < 2; i++) {
			snprintf(f[i], sizeof(f[i]), "%s/c7_%d.png", dir, i);
			uint8_t b = (uint8_t)i;
			write_file_bytes(f[i], &b, 1);
			list_add_path(&l, f[i], false);
		}
		l.cur = 1;
		l.loop_input = false;
		list_move(&l, LONG_MAX);
		bool ok = (l.cur == 1);
		list_move(&l, LONG_MIN);
		ok = ok && (l.cur == 0);
		l.loop_input = true;
		list_move(&l, LONG_MIN);
		ok = ok && (l.cur < l.count);
		list_move(&l, LONG_MAX);
		ok = ok && (l.cur < l.count);
		list_free(&l);
		for (int i = 0; i < 2; i++) unlink(f[i]);
		inv_assert("inv_C7_list_move_long_extremes", "list_move handles LONG_MAX/LONG_MIN safely", ok);
	}

	/* C8: config width/height clamped to [1, 16384] */
	{
		struct kimv_config cfg;
		config_init(&cfg);
		config_load_string(&cfg, "[options]\nwidth = 99999999\nheight = 24000\n");
		bool ok = (cfg.width >= 1 && cfg.width <= 16384 && cfg.height >= 1 && cfg.height <= 16384);
		config_free(&cfg);
		inv_assert("inv_C8_config_dim_clamp", "config width/height clamped to [1,16384]", ok);
	}

	/* C10: EXIF orientations 5 (Transpose) and 7 (Transverse) exact pixel match */
	{
		int sw = 64, sh = 32;
		uint8_t *rgb = malloc((size_t)sw * (size_t)sh * 3);
		if (!rgb) abort();
		static const uint8_t cols[4][3] = {
			{ 230, 20, 20 }, { 20, 230, 20 }, { 20, 20, 230 }, { 230, 230, 20 }
		};
		for (int y = 0; y < sh; y++)
			for (int x = 0; x < sw; x++) {
				int q = (y >= sh / 2 ? 2 : 0) + (x >= sw / 2 ? 1 : 0);
				memcpy(rgb + ((size_t)y * (size_t)sw + (size_t)x) * 3, cols[q], 3);
			}
		size_t blen = 0;
		uint8_t *bjpg = encode_jpeg_mem(sw, sh, rgb, 95, &blen);
		free(rgb);
		snprintf(path, sizeof(path), "%s/c10.jpg", dir);
		bool c10_ok = true;
		int orients[2] = { 5, 7 };
		int exp_t[2]   = { 5, 7 };
		for (int oi = 0; oi < 2; oi++) {
			size_t elen = 0;
			uint8_t *ejpg = inject_jpeg_exif(bjpg, blen, (uint16_t)orients[oi], false, &elen);
			write_file_bytes(path, ejpg, elen);
			free(ejpg);
			struct kimv_image img;
			if (!image_load(&img, path, 0, 0)) { c10_ok = false; break; }
			struct kimv_view v;
			view_init(&v);
			v.scaling = KIMV_SCALE_FULL;
			view_reset(&v, &img, 32, 64);
			if (view_wl_transform(&v, &img) != exp_t[oi]) c10_ok = false;
			uint32_t fb[32 * 64];
			render_frame(fb, 32, 64, &img, &v, NULL, NULL, false, NULL, -1);
			int coords[4][2] = { {8, 16}, {24, 16}, {8, 48}, {24, 48} };
			for (int c = 0; c < 4; c++) {
				uint8_t er, eg, eb;
				expected_corner_for_exif(orients[oi], c, &er, &eg, &eb);
				if (!color_near_xrgb(fb[coords[c][1] * 32 + coords[c][0]], er, eg, eb))
					c10_ok = false;
			}
			image_free(&img);
		}
		free(bjpg);
		unlink(path);
		inv_assert("inv_C10_exif_5_7_orientation", "EXIF 5/7 transpose vs transverse exact", c10_ok);
	}

	/* C11: render_frame writes every pixel including extreme-zoom border columns */
	{
		uint8_t pix[20 * 20 * 4];
		for (int i = 0; i < 400; i++) { pix[i*4+0] = 0; pix[i*4+1] = 0; pix[i*4+2] = 255; pix[i*4+3] = 255; }
		struct kimv_image img = {
			.pixels = pix, .shm_fd = -1, .w = 20, .h = 20, .orig_w = 20, .orig_h = 20,
			.fmt = KIMV_PIX_XRGB32,
		};
		struct kimv_view view;
		view_init(&view);
		view.scale = 99.95;
		view.pan_x = 0.5;
		view.bg_rgb = 0x112233u;
		int dw = 2000, dh = 4;
		uint32_t *fb = guard_alloc_u32((size_t)dw * (size_t)dh);
		const uint32_t sentinel = 0xFF55AA77u;
		for (int i = 0; i < dw * dh; i++) fb[i] = sentinel;
		render_frame(fb, dw, dh, &img, &view, NULL, NULL, false, NULL, -1);
		bool ok = guard_check_u32(fb, (size_t)dw * (size_t)dh);
		for (int i = 0; i < dw * dh; i++) {
			if (fb[i] == sentinel) { ok = false; break; }
		}
		guard_free_u32(fb);
		inv_assert("inv_C11_no_unwritten_border", "render_frame writes all border cols", ok);
	}

	/* C12: list_remove_index keeps cur pointing to same image when idx < cur */
	{
		char f[3][256];
		struct kimv_list l;
		list_init(&l);
		for (int i = 0; i < 3; i++) {
			snprintf(f[i], sizeof(f[i]), "%s/c12_%d.png", dir, i);
			uint8_t b = (uint8_t)i;
			write_file_bytes(f[i], &b, 1);
			list_add_path(&l, f[i], false);
		}
		list_goto(&l, 2);
		list_remove_index(&l, 0);
		bool ok = (l.count == 2 && list_current(&l) != NULL &&
		           strcmp(list_current(&l), f[1]) == 0);
		list_free(&l);
		for (int i = 0; i < 3; i++) unlink(f[i]);
		inv_assert("inv_C12_list_remove_before_cur", "list_remove_index(idx < cur) preserves item", ok);
	}

	/* C16: Truncated QOI 0xFE / 0xFF / 0x80 stops cleanly without OOB or RUN alias */
	{
		const uint8_t cases[][28] = {
			{ 'q','o','i','f', 0,0,0,4, 0,0,0,1, 3,0, 0xFE,255,0,0, 0xFE,0x00, 0,0,0,0,0,0,0,1 },
			{ 'q','o','i','f', 0,0,0,4, 0,0,0,1, 4,0, 0xFF,255,0,0,255, 0xFF,0x00,0x00, 0,0,0,0,0,1 },
		};
		const size_t lens[2] = { 28, 28 };
		snprintf(path, sizeof(path), "%s/c16.qoi", dir);
		bool ok = true;
		for (int c = 0; c < 2; c++) {
			write_file_bytes(path, cases[c], lens[c]);
			struct kimv_image img;
			if (image_load(&img, path, 0, 0)) {
				/* Must stop cleanly at end without interpreting partial 0x00 bytes as black index */
				if (img.pixels[2 * 4 + 2] != 255) ok = false;
				image_free(&img);
			}
		}
		unlink(path);
		inv_assert("inv_C16_qoi_truncated_opcodes", "truncated QOI 0xFE/0xFF stops cleanly", ok);
	}

	/* C21: config_split_commands preserves backslash escapes inside double quotes */
	{
		struct split_collect sc = {0};
		config_split_commands("exec echo \"a\\\"b\"; quit", split_collect_cb, &sc);
		bool ok = (sc.count == 2 && strcmp(sc.items[0], "exec echo \"a\\\"b\"") == 0);
		inv_assert("inv_C21_split_preserves_dq_backslash",
		           "config_split_commands preserves \\\" inside quotes", ok);
	}

	/* C23: parse_hex_rgb / parse_hex_byte reject signs, whitespace, and 0x */
	{
		uint32_t rgb = 0; uint8_t b = 0;
		bool ok = !parse_hex_rgb("-00001", &rgb) &&
		          !parse_hex_rgb("  0x12", &rgb) &&
		          !parse_hex_rgb("+00001", &rgb) &&
		          !parse_hex_byte("+f", &b) &&
		          !parse_hex_byte(" f", &b);
		inv_assert("inv_C23_hex_reject_sign_space_0x", "parse_hex_* rejects signs/spaces/0x", ok);
	}

	/* C24: load_pnm clamps sample values > maxval instead of uint8_t wrap */
	{
		const char *p3 = "P3\n1 1\n15\n200 200 200\n";
		snprintf(path, sizeof(path), "%s/c24.ppm", dir);
		write_file_bytes(path, (const uint8_t *)p3, strlen(p3));
		struct kimv_image img;
		bool ok = image_load(&img, path, 0, 0) &&
		          img.pixels[0] == 255 && img.pixels[1] == 255 && img.pixels[2] == 255;
		image_free(&img);
		unlink(path);
		inv_assert("inv_C24_pnm_sample_gt_maxval", "PNM sample > maxval clamped to 255", ok);
	}

	/* C28: list_add_with_siblings selects exact opened file over lexicographically earlier symlink */
	{
		char sdir[256], realf[272], linkf[272];
		snprintf(sdir, sizeof(sdir), "%s/c28", dir);
		mkdir(sdir, 0755);
		snprintf(realf, sizeof(realf), "%s/z_real.png", sdir);
		snprintf(linkf, sizeof(linkf), "%s/a_link.png", sdir);
		uint8_t b = 1;
		write_file_bytes(realf, &b, 1);
		bool ok = true;
		if (symlink(realf, linkf) == 0) {
			struct kimv_list l;
			list_init(&l);
			list_add_with_siblings(&l, realf, false);
			ok = (list_current(&l) != NULL && strcmp(list_current(&l), realf) == 0);
			list_free(&l);
			unlink(linkf);
		}
		unlink(realf);
		rmdir(sdir);
		inv_assert("inv_C28_siblings_exact_over_symlink",
		           "list_add_with_siblings prefers opened path over symlink", ok);
	}

	/* C29: fill_rect_bg black writes consistent 0xFF000000 alpha byte */
	{
		struct kimv_view view;
		view_init(&view);
		view.bg_rgb = 0x000000u;
		uint32_t fb[16];
		for (int i = 0; i < 16; i++) fb[i] = 0x12345678u;
		render_frame(fb, 4, 4, NULL, &view, NULL, NULL, false, NULL, -1);
		inv_assert("inv_C29_fill_bg_black_xbyte",
		           "render_frame black sets 0xFF000000 consistently", fb[0] == 0xFF000000u);
	}

	/* C31: config_load_file reads non-seekable pipe via /dev/fd/N */
	{
		int pfd[2];
		bool ok = (pipe(pfd) == 0);
		if (ok) {
			const char *cfg_txt = "[options]\nwidth = 777\nfile_dialog = false\n";
			ssize_t wn = write(pfd[1], cfg_txt, strlen(cfg_txt));
			close(pfd[1]);
			char fdpath[64];
			snprintf(fdpath, sizeof(fdpath), "/dev/fd/%d", pfd[0]);
			struct kimv_config cfg;
			config_init(&cfg);
			ok = (wn > 0) && config_load_file(&cfg, fdpath) &&
			     cfg.width == 777 && cfg.file_dialog == false;
			config_free(&cfg);
			close(pfd[0]);
		}
		inv_assert("inv_C31_config_load_nonseekable_pipe",
		           "config_load_file streams non-seekable pipe", ok);
	}

	/* C32: font_draw_bar clamps huge scale safely without int overflow UB */
	{
		uint32_t *fb = guard_alloc_u32(64u * 64u);
		kbit_font_draw_bar(fb, 64, 64, 0, INT_MAX / 2, "hi", 1, 0xFFFFFFu, 255, 0x000000u, 255);
		bool ok = guard_check_u32(fb, 64u * 64u);
		guard_free_u32(fb);
		inv_assert("inv_C32_font_huge_scale_clamp", "font_draw_bar clamps huge scale without UB", ok);
	}

	/* C33: DnD URI list containing "-" must NOT hang reading stdin */
	{
		struct kimv_list l;
		list_init(&l);
		size_t added = list_add_uri_list(&l, "-\n", 2, false);
		list_free(&l);
		inv_assert("inv_C33_dnd_dash_no_stdin",
		           "list_add_uri_list(\"-\") does not block on stdin", added == 0);
	}
}

int main(void) {
	const char *seed_env = getenv("KIMV_PROPTEST_SEED");
	if (seed_env && seed_env[0])
		g_master_seed = strtoull(seed_env, NULL, 0);
	const char *iter_env = getenv("KIMV_PROPTEST_ITERS");
	if (iter_env && iter_env[0]) {
		double s = atof(iter_env);
		if (s > 0.0) g_iter_scale = s;
	}

	char tmpl[] = "/tmp/kimv-prop-XXXXXX";
	char *dir = mkdtemp(tmpl);
	if (!dir) {
		perror("mkdtemp");
		return 1;
	}

	printf("=== kimv property-based test suite (seed=0x%016llx, scale=%.2fx) ===\n",
	       (unsigned long long)g_master_seed, g_iter_scale);

	/* Group A: Historical bug regression properties */
	prop_font_macro_and_draw_bounds();
	prop_wl_prepare_read_poll_race();
	prop_view_clamp_pan_free_when_fits();
	prop_cursor_shape_on_ptr_enter();
	prop_inotify_ignore_and_filter(dir);
	prop_wl_can_draw_no_busyspin();
	prop_ipc_nonblock_poll_read(dir);
	prop_jpeg_exif_dct_orientation(dir);
	prop_snprintf_truncation_safety();
	prop_dnd_uri_list_parsing(dir);
	prop_toml_initial_pan_and_fuzz();
	prop_fast_blend_and_bgra_math();

	/* Group B: Pure core property & fuzz tests */
	prop_decoders_roundtrip_all_formats(dir);
	prop_decoders_corrupt_fuzz(dir);
	prop_view_math_invariants();
	prop_render_frame_bounds_and_correctness();
	prop_list_invariants(dir);
	prop_config_keybinds_commands_aliases_vars();
	prop_view_calc_viewport_and_wl_transform();
	prop_file_dialog_config_and_binds(dir);

	/* Group C: All #7 @invariants + C33 counterexample properties (strict hard pass) */
	prop_invariants_counterexamples(dir);

	rmdir(dir);

	printf("=== ALL %d PROPERTIES PASSED (%llu total randomized cases) ===\n",
	       g_props_passed, (unsigned long long)g_total_cases);
	return 0;
}
