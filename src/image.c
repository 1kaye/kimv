#include "image.h"
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <nsgif.h>
#include <png.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <webp/decode.h>
#include <webp/demux.h>

#define MAX_IMAGE_DIM   65535
#define MAX_IMAGE_BYTES (512ULL * 1024ULL * 1024ULL)

struct gif_bitmap { uint8_t *buf; size_t bytes; };
struct kimv_anim {
	bool is_gif;
	uint8_t *file_map;
	size_t file_size;
	nsgif_t *gif;
	WebPAnimDecoder *webp_dec;
	int webp_prev_ts;
};

static uint64_t next_gen(void) { static uint64_t g = 1; return g++; }

static void free_pix(uint8_t *p, size_t bytes, int fd) {
	if (p && bytes > 0) munmap(p, bytes);
	if (fd >= 0) close(fd);
}

static uint8_t *alloc_pixels(int w, int h, size_t *out_bytes, int *out_fd) {
	if (w <= 0 || h <= 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return NULL;
	uint64_t bytes = (uint64_t)w * (uint64_t)h * 4ULL;
	if (bytes == 0 || bytes > MAX_IMAGE_BYTES || bytes > (uint64_t)INT32_MAX) return NULL;
	int fd = memfd_create("kimv-img", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, (off_t)bytes) != 0) { if (fd >= 0) close(fd); return NULL; }
	void *p = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) { close(fd); return NULL; }
	if (out_fd) *out_fd = fd; else close(fd);
	*out_bytes = (size_t)bytes;
	return (uint8_t *)p;
}

static void premul_bgra(uint8_t *p, size_t n) {
	for (size_t i = 0; i < n; i++, p += 4) {
		uint32_t a = p[3];
		if (a == 255) continue;
		if (a == 0) { p[0] = p[1] = p[2] = 0; continue; }
		for (int c = 0; c < 3; c++) { uint32_t v = p[c] * a; p[c] = (uint8_t)((v + 1u + (v >> 8)) >> 8); }
	}
}

static void set_img(struct kimv_image *img, uint8_t *pix, size_t bytes, int fd,
                    int w, int h, int ow, int oh, enum kimv_pixfmt fmt) {
	img->pixels = pix; img->pixels_bytes = bytes; img->shm_fd = fd; img->gen = next_gen();
	img->w = w; img->h = h; img->orig_w = ow; img->orig_h = oh; img->fmt = fmt;
}

static uint8_t *map_file(const char *path, size_t *out_size) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	if (fd < 0) return NULL;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) { close(fd); return NULL; }
	void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (p == MAP_FAILED) return NULL;
	*out_size = (size_t)st.st_size;
	return (uint8_t *)p;
}

static uint16_t rd16(const uint8_t *p, bool le) {
	return le ? (uint16_t)(p[0] | (p[1] << 8)) : (uint16_t)((p[0] << 8) | p[1]);
}
static uint32_t rd32(const uint8_t *p, bool le) {
	return le ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24))
	          : (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]);
}

/* EXIF 1..8 (tag 0x0112): forward = flip_h first, then CW rot. 5=Transpose, 7=Transverse. */
static void parse_jpeg_exif(const uint8_t *d, size_t len, int *rot, bool *flip) {
	static const struct { uint16_t rot; bool flip; } lut[9] = {
		[2]={0,true}, [3]={180,false}, [4]={180,true},
		[5]={270,true}, [6]={90,false}, [7]={90,true}, [8]={270,false},
	};
	*rot = 0; *flip = false;
	if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return;
	for (size_t pos = 2; pos + 4 <= len; ) {
		if (d[pos] != 0xFF) return;
		while (pos < len && d[pos] == 0xFF) pos++;
		if (pos >= len) return;
		uint8_t m = d[pos++];
		if (m == 0xDA || m == 0xD9 || pos + 2 > len) return;
		uint16_t slen = rd16(d + pos, false);
		if (slen < 2 || slen > len - pos) return;
		if (m == 0xE1 && slen >= 16 && memcmp(d + pos + 2, "Exif\0\0", 6) == 0) {
			const uint8_t *t = d + pos + 8;
			size_t tlen = (size_t)slen - 8;
			if (tlen < 8 || !((t[0] == 'I' && t[1] == 'I') || (t[0] == 'M' && t[1] == 'M'))) return;
			bool le = (t[0] == 'I');
			uint32_t off = rd32(t + 4, le);
			if (off > tlen - 2) return;
			uint16_t cnt = rd16(t + off, le);
			for (size_t i = 0, e = off + 2; i < cnt && e + 12 <= tlen; i++, e += 12) {
				if (rd16(t + e, le) == 0x0112) {
					uint16_t v = rd16(t + e + 8, le);
					if (v >= 2 && v <= 8) { *rot = lut[v].rot; *flip = lut[v].flip; }
					return;
				}
			}
			return;
		}
		pos += slen;
	}
}

static bool load_jpeg(struct kimv_image *img, const uint8_t *data, size_t size, int target_w, int target_h) {
	tjhandle tj = tjInitDecompress();
	int ow = 0, oh = 0, sub = 0, cs = 0, erot = 0;
	bool eflip = false;
	if (!tj) return false;
	if (tjDecompressHeader3(tj, data, (unsigned long)size, &ow, &oh, &sub, &cs) != 0) { tjDestroy(tj); return false; }
	parse_jpeg_exif(data, size, &erot, &eflip);
	bool swap = (erot == 90 || erot == 270);
	int tw = swap ? target_h : target_w, th = swap ? target_w : target_h, dw = ow, dh = oh;
	if (tw > 0 && th > 0) {
		int nsf = 0;
		tjscalingfactor *sfs = tjGetScalingFactors(&nsf);
		for (int i = 0; sfs && i < nsf; i++) {
			if (sfs[i].num > sfs[i].denom) continue;
			int sw = TJSCALED(ow, sfs[i]), sh = TJSCALED(oh, sfs[i]);
			if ((sw >= tw || sh >= th) && (uint64_t)sw * sh < (uint64_t)dw * dh) { dw = sw; dh = sh; }
		}
	}
	size_t bytes = 0; int fd = -1;
	uint8_t *pix = alloc_pixels(dw, dh, &bytes, &fd);
	if (!pix || tjDecompress2(tj, data, (unsigned long)size, pix, dw, dw * 4, dh, TJPF_BGRX, TJFLAG_FASTDCT) != 0) {
		free_pix(pix, bytes, fd); tjDestroy(tj); return false;
	}
	tjDestroy(tj);
	set_img(img, pix, bytes, fd, dw, dh, ow, oh, KIMV_PIX_XRGB32);
	img->is_downscaled = (dw < ow || dh < oh); img->exif_rot = erot; img->exif_flip_h = eflip;
	return true;
}

static bool load_png(struct kimv_image *img, const uint8_t *data, size_t size) {
	png_image pi = { .version = PNG_IMAGE_VERSION };
	if (!png_image_begin_read_from_memory(&pi, data, size)) return false;
	if (pi.width == 0 || pi.height == 0 || pi.width > MAX_IMAGE_DIM || pi.height > MAX_IMAGE_DIM) {
		png_image_free(&pi); return false;
	}
	bool alpha = (pi.format & PNG_FORMAT_FLAG_ALPHA) != 0;
	pi.format = PNG_FORMAT_BGRA;
	int w = (int)pi.width, h = (int)pi.height, fd = -1;
	size_t bytes = 0;
	uint8_t *pix = alloc_pixels(w, h, &bytes, &fd);
	if (!pix || !png_image_finish_read(&pi, NULL, pix, (png_int_32)(w * 4), NULL)) {
		png_image_free(&pi); free_pix(pix, bytes, fd); return false;
	}
	if (alpha) premul_bgra(pix, (size_t)w * (size_t)h);
	set_img(img, pix, bytes, fd, w, h, w, h, alpha ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32);
	return true;
}

static bool load_webp(struct kimv_image *img, uint8_t *file_map, size_t size, bool *took_map) {
	WebPBitstreamFeatures f;
	if (WebPGetFeatures(file_map, size, &f) != VP8_STATUS_OK) return false;
	if (!f.has_animation) {
		size_t bytes = 0; int fd = -1;
		uint8_t *pix = alloc_pixels(f.width, f.height, &bytes, &fd);
		if (!pix || !WebPDecodeBGRAInto(file_map, size, pix, bytes, f.width * 4)) {
			free_pix(pix, bytes, fd); return false;
		}
		if (f.has_alpha) premul_bgra(pix, (size_t)f.width * (size_t)f.height);
		set_img(img, pix, bytes, fd, f.width, f.height, f.width, f.height,
		        f.has_alpha ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32);
		return true;
	}
	WebPAnimDecoderOptions opt;
	WebPAnimDecoderOptionsInit(&opt);
	opt.color_mode = MODE_bgrA; opt.use_threads = 1;
	WebPData wd = { file_map, size };
	WebPAnimDecoder *dec = WebPAnimDecoderNew(&wd, &opt);
	WebPAnimInfo info;
	if (!dec) return false;
	if (!WebPAnimDecoderGetInfo(dec, &info) || info.canvas_width == 0 || info.canvas_height == 0 ||
	    info.canvas_width > MAX_IMAGE_DIM || info.canvas_height > MAX_IMAGE_DIM ||
	    (uint64_t)info.canvas_width * (uint64_t)info.canvas_height * 4ULL > MAX_IMAGE_BYTES) {
		WebPAnimDecoderDelete(dec); return false;
	}
	uint8_t *buf = NULL; int ts = 0;
	struct kimv_anim *anim = NULL;
	if (!WebPAnimDecoderGetNext(dec, &buf, &ts) || !(anim = calloc(1, sizeof(*anim)))) {
		WebPAnimDecoderDelete(dec); return false;
	}
	anim->file_map = file_map; anim->file_size = size; anim->webp_dec = dec; anim->webp_prev_ts = ts;
	*took_map = true;
	int w = (int)info.canvas_width, h = (int)info.canvas_height;
	set_img(img, buf, 0, -1, w, h, w, h, KIMV_PIX_ARGB32);
	img->is_animated = img->playing = info.frame_count > 1;
	img->frame_delay_ms = ts > 0 ? ts : 100; img->anim = anim;
	return true;
}

static nsgif_bitmap_t *gif_bm_create(int w, int h) {
	struct gif_bitmap *bm = malloc(sizeof(*bm));
	if (!bm) return NULL;
	if (!(bm->buf = alloc_pixels(w, h, &bm->bytes, NULL))) { free(bm); return NULL; }
	return bm;
}
static void gif_bm_destroy(nsgif_bitmap_t *b) {
	struct gif_bitmap *bm = (struct gif_bitmap *)b;
	if (bm) { if (bm->buf) munmap(bm->buf, bm->bytes); free(bm); }
}
static uint8_t *gif_bm_buf(nsgif_bitmap_t *b) { return ((struct gif_bitmap *)b)->buf; }
static const nsgif_bitmap_cb_vt gif_vt = { .create = gif_bm_create, .destroy = gif_bm_destroy, .get_buffer = gif_bm_buf };

static bool gif_decode_next(nsgif_t *gif, int w, int h, uint8_t **out_pix, int *out_delay) {
	nsgif_rect_t area; uint32_t dcs = 0, idx = 0; nsgif_bitmap_t *bm = NULL;
	nsgif_error err = nsgif_frame_prepare(gif, &area, &dcs, &idx);
	if (err == NSGIF_ERR_ANIMATION_END) { nsgif_reset(gif); err = nsgif_frame_prepare(gif, &area, &dcs, &idx); }
	if (err != NSGIF_OK || nsgif_frame_decode(gif, idx, &bm) != NSGIF_OK || !bm) return false;
	*out_pix = ((struct gif_bitmap *)bm)->buf;
	premul_bgra(*out_pix, (size_t)w * (size_t)h);
	*out_delay = (dcs == NSGIF_INFINITE || dcs == 0) ? 100 : (int)(dcs * 10);
	return true;
}

static bool load_gif(struct kimv_image *img, uint8_t *file_map, size_t size, bool *took_map) {
	nsgif_t *gif = NULL;
	if (nsgif_create(&gif_vt, NSGIF_BITMAP_FMT_B8G8R8A8, &gif) != NSGIF_OK) return false;
	nsgif_data_scan(gif, size, file_map);
	nsgif_data_complete(gif);
	const nsgif_info_t *info = nsgif_get_info(gif);
	uint8_t *pix = NULL; int delay = 100;
	struct kimv_anim *anim = NULL;
	if (!info || info->width == 0 || info->height == 0 || info->width > MAX_IMAGE_DIM ||
	    info->height > MAX_IMAGE_DIM || info->frame_count == 0 ||
	    !gif_decode_next(gif, (int)info->width, (int)info->height, &pix, &delay) ||
	    !(anim = calloc(1, sizeof(*anim)))) {
		nsgif_destroy(gif); return false;
	}
	anim->is_gif = true; anim->file_map = file_map; anim->file_size = size; anim->gif = gif;
	*took_map = true;
	int w = (int)info->width, h = (int)info->height;
	set_img(img, pix, 0, -1, w, h, w, h, KIMV_PIX_ARGB32);
	img->is_animated = img->playing = info->frame_count > 1;
	img->frame_delay_ms = delay; img->anim = anim;
	return true;
}

static bool load_qoi(struct kimv_image *img, const uint8_t *d, size_t size) {
	if (size < 22 || memcmp(d, "qoif", 4) != 0) return false;
	uint32_t w = rd32(d + 4, false), h = rd32(d + 8, false);
	uint8_t ch = d[12];
	if ((ch != 3 && ch != 4) || w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) return false;
	size_t bytes = 0, p = 14, end = size - 8, total = (size_t)w * (size_t)h;
	int fd = -1, run = 0;
	uint8_t *pix = alloc_pixels((int)w, (int)h, &bytes, &fd);
	if (!pix) return false;
	uint8_t idx[64][4] = {{0}}, r = 0, g = 0, b = 0, a = 255;
	for (size_t i = 0; i < total; i++) {
		if (run > 0) { run--; }
		else if (p < end) {
			uint8_t b1 = d[p++];
			if (b1 == 0xFE) { if (p + 3 > end) p = end; else { r = d[p++]; g = d[p++]; b = d[p++]; } }
			else if (b1 == 0xFF) { if (p + 4 > end) p = end; else { r = d[p++]; g = d[p++]; b = d[p++]; a = d[p++]; } }
			else if ((b1 & 0xC0) == 0x00) { int k = b1 & 63; r = idx[k][0]; g = idx[k][1]; b = idx[k][2]; a = idx[k][3]; }
			else if ((b1 & 0xC0) == 0x40) { r += ((b1 >> 4) & 3) - 2; g += ((b1 >> 2) & 3) - 2; b += (b1 & 3) - 2; }
			else if ((b1 & 0xC0) == 0x80) {
				if (p >= end) p = end; else {
					uint8_t b2 = d[p++]; int vg = (b1 & 63) - 32;
					r += (uint8_t)(vg - 8 + ((b2 >> 4) & 15)); g += (uint8_t)vg; b += (uint8_t)(vg - 8 + (b2 & 15));
				}
			} else run = b1 & 63;
			int k = (r * 3 + g * 5 + b * 7 + a * 11) & 63;
			idx[k][0] = r; idx[k][1] = g; idx[k][2] = b; idx[k][3] = a;
		}
		uint8_t *o = pix + i * 4;
		o[0] = b; o[1] = g; o[2] = r; o[3] = ch == 4 ? a : 255;
	}
	if (ch == 4) premul_bgra(pix, total);
	set_img(img, pix, bytes, fd, (int)w, (int)h, (int)w, (int)h, ch == 4 ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32);
	return true;
}

static bool load_bmp(struct kimv_image *img, const uint8_t *d, size_t size) {
	if (size < 54 || d[0] != 'B' || d[1] != 'M') return false;
	uint32_t off = rd32(d + 10, true), dib = rd32(d + 14, true), comp = rd32(d + 30, true);
	int32_t w = (int32_t)rd32(d + 18, true), h_raw = (int32_t)rd32(d + 22, true);
	uint16_t bpp = rd16(d + 28, true);
	if (dib < 40 || off >= size || w <= 0 || w > MAX_IMAGE_DIM || h_raw == 0 || h_raw == INT32_MIN ||
	    comp != 0 || (bpp != 24 && bpp != 32))
		return false;
	bool top = h_raw < 0;
	uint32_t h = top ? (uint32_t)-(int64_t)h_raw : (uint32_t)h_raw;
	if (h > MAX_IMAGE_DIM) return false;
	size_t sbpp = (size_t)(bpp / 8), sstr = ((size_t)w * sbpp + 3u) & ~(size_t)3, bytes = 0;
	if (sstr > (size - off) / (size_t)h) return false;
	int fd = -1;
	uint8_t *pix = alloc_pixels(w, (int)h, &bytes, &fd);
	if (!pix) return false;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *s = d + off + (size_t)(top ? y : h - 1 - y) * sstr;
		uint8_t *o = pix + (size_t)y * (size_t)w * 4u;
		if (sbpp == 4) memcpy(o, s, (size_t)w * 4u);
		else for (int x = 0; x < w; x++, s += 3, o += 4) { o[0] = s[0]; o[1] = s[1]; o[2] = s[2]; o[3] = 255; }
	}
	if (sbpp == 4) premul_bgra(pix, (size_t)w * (size_t)h);
	set_img(img, pix, bytes, fd, w, (int)h, w, (int)h, sbpp == 4 ? KIMV_PIX_ARGB32 : KIMV_PIX_XRGB32);
	return true;
}

static bool load_farbfeld(struct kimv_image *img, const uint8_t *d, size_t size) {
	if (size < 16 || memcmp(d, "farbfeld", 8) != 0) return false;
	uint32_t w = rd32(d + 8, false), h = rd32(d + 12, false);
	if (w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM || (uint64_t)w * h * 8ULL > size - 16)
		return false;
	size_t bytes = 0, total = (size_t)w * (size_t)h; int fd = -1;
	uint8_t *pix = alloc_pixels((int)w, (int)h, &bytes, &fd);
	if (!pix) return false;
	const uint8_t *s = d + 16;
	for (size_t i = 0; i < total; i++, s += 8) {
		uint8_t *o = pix + i * 4;
		o[0] = s[4]; o[1] = s[2]; o[2] = s[0]; o[3] = s[6];
	}
	premul_bgra(pix, total);
	set_img(img, pix, bytes, fd, (int)w, (int)h, (int)w, (int)h, KIMV_PIX_ARGB32);
	return true;
}

static bool pnm_int(const uint8_t *d, size_t sz, size_t *pos, int *out) {
	while (*pos < sz) {
		if (d[*pos] == '#') { while (*pos < sz && d[*pos] != '\n') (*pos)++; }
		else if (isspace(d[*pos])) (*pos)++;
		else break;
	}
	if (*pos >= sz || !isdigit(d[*pos])) return false;
	int v = 0;
	while (*pos < sz && isdigit(d[*pos])) { v = v * 10 + (d[(*pos)++] - '0'); if (v > 1000000) return false; }
	*out = v;
	return true;
}

static bool load_pnm(struct kimv_image *img, const uint8_t *d, size_t size) {
	if (size < 7 || d[0] != 'P' || (d[1] != '3' && d[1] != '5' && d[1] != '6')) return false;
	char k = (char)d[1]; size_t pos = 2, bytes = 0; int w = 0, h = 0, mv = 0, fd = -1;
	if (!pnm_int(d, size, &pos, &w) || !pnm_int(d, size, &pos, &h) || !pnm_int(d, size, &pos, &mv) ||
	    w <= 0 || h <= 0 || mv <= 0 || mv > 255 || pos >= size || !isspace(d[pos]))
		return false;
	pos++;
	uint8_t *pix = alloc_pixels(w, h, &bytes, &fd);
	if (!pix) return false;
	size_t total = (size_t)w * (size_t)h;
	if ((k == '6' && total * 3u > size - pos) || (k == '5' && total > size - pos)) { free_pix(pix, bytes, fd); return false; }
	const uint8_t *s = d + pos;
	for (size_t i = 0; i < total; i++) {
		int c[3];
		if (k == '6') { c[0] = s[2]; c[1] = s[1]; c[2] = s[0]; s += 3; }
		else if (k == '5') c[0] = c[1] = c[2] = *s++;
		else if (!pnm_int(d, size, &pos, &c[2]) || !pnm_int(d, size, &pos, &c[1]) || !pnm_int(d, size, &pos, &c[0])) {
			free_pix(pix, bytes, fd); return false;
		}
		uint8_t *o = pix + i * 4;
		for (int j = 0; j < 3; j++) o[j] = (uint8_t)((c[j] < 0 ? 0 : (c[j] > mv ? mv : c[j])) * 255 / mv);
		o[3] = 255;
	}
	set_img(img, pix, bytes, fd, w, h, w, h, KIMV_PIX_XRGB32);
	return true;
}

bool image_load(struct kimv_image *img, const char *path, int target_w, int target_h) {
	memset(img, 0, sizeof(*img)); img->shm_fd = -1;
	size_t sz = 0; uint8_t *d = map_file(path, &sz);
	if (!d) return false;
	bool ok = false, took = false;
	if (sz >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) ok = load_jpeg(img, d, sz, target_w, target_h);
	else if (sz >= 8 && !memcmp(d, "\x89PNG\r\n\x1a\n", 8)) ok = load_png(img, d, sz);
	else if (sz >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) ok = load_webp(img, d, sz, &took);
	else if (sz >= 6 && (!memcmp(d, "GIF87a", 6) || !memcmp(d, "GIF89a", 6))) ok = load_gif(img, d, sz, &took);
	else if (sz >= 4 && !memcmp(d, "qoif", 4)) ok = load_qoi(img, d, sz);
	else if (sz >= 2 && d[0] == 'B' && d[1] == 'M') ok = load_bmp(img, d, sz);
	else if (sz >= 8 && !memcmp(d, "farbfeld", 8)) ok = load_farbfeld(img, d, sz);
	else if (sz >= 3 && d[0] == 'P' && (d[1] == '3' || d[1] == '5' || d[1] == '6')) ok = load_pnm(img, d, sz);
	if (!took) munmap(d, sz);
	if (!ok) { memset(img, 0, sizeof(*img)); img->shm_fd = -1; }
	return ok;
}

bool image_upgrade_fullres(struct kimv_image *img, const char *path) {
	struct kimv_image full;
	if (!img->is_downscaled || !path || !image_load(&full, path, 0, 0)) return false;
	image_free(img); *img = full; return true;
}

bool image_next_frame(struct kimv_image *img) {
	if (!img->anim || !img->is_animated) return false;
	if (img->anim->is_gif) {
		if (!gif_decode_next(img->anim->gif, img->w, img->h, &img->pixels, &img->frame_delay_ms)) return false;
		img->gen = next_gen(); return true;
	}
	WebPAnimDecoder *dec = img->anim->webp_dec;
	if (!WebPAnimDecoderHasMoreFrames(dec)) { WebPAnimDecoderReset(dec); img->anim->webp_prev_ts = 0; }
	uint8_t *buf = NULL; int ts = 0;
	if (!WebPAnimDecoderGetNext(dec, &buf, &ts)) return false;
	int delta = ts - img->anim->webp_prev_ts;
	img->anim->webp_prev_ts = ts; img->pixels = buf;
	img->frame_delay_ms = delta > 0 ? delta : 100; img->gen = next_gen();
	return true;
}

void image_free(struct kimv_image *img) {
	if (!img) return;
	if (img->anim) {
		if (img->anim->is_gif && img->anim->gif) nsgif_destroy(img->anim->gif);
		else if (img->anim->webp_dec) WebPAnimDecoderDelete(img->anim->webp_dec);
		if (img->anim->file_map) munmap(img->anim->file_map, img->anim->file_size);
		free(img->anim);
	}
	if (img->pixels && img->pixels_bytes > 0) free_pix(img->pixels, img->pixels_bytes, img->shm_fd);
	memset(img, 0, sizeof(*img)); img->shm_fd = -1;
}

bool image_has_supported_ext(const char *path) {
	const char *dot = strrchr(path, '.');
	if (!dot || !dot[1]) return false;
	static const char *const exts[] = {
		"jpg","jpeg","jpe","jfif","png","webp","gif","bmp","qoi","ppm","pgm","pnm","ff"
	};
	for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
		if (strcasecmp(dot + 1, exts[i]) == 0) return true;
	return false;
}
