#include "image.h"

#include <ctype.h>
#include <fcntl.h>
#include <nsgif.h>
#include <png.h>
#include <stdio.h>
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

enum anim_kind {
	ANIM_NONE = 0,
	ANIM_GIF,
	ANIM_WEBP,
};

struct gif_bitmap {
	uint8_t *buf;
	size_t bytes;
};

struct kimv_anim {
	enum anim_kind kind;
	uint8_t *file_map;
	size_t file_size;
	/* GIF */
	nsgif_t *gif;
	/* WebP */
	WebPAnimDecoder *webp_dec;
	int webp_prev_ts;
};

static uint8_t *alloc_pixels(int w, int h, int bpp, size_t *out_bytes) {
	if (w <= 0 || h <= 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM)
		return NULL;
	uint64_t bytes = (uint64_t)w * (uint64_t)h * (uint64_t)bpp;
	if (bytes == 0 || bytes > MAX_IMAGE_BYTES)
		return NULL;
	/* Direct mmap guarantees munmap() immediately releases physical pages to OS. */
	void *p = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	*out_bytes = (size_t)bytes;
	return (uint8_t *)p;
}

static uint8_t *map_file(const char *path, size_t *out_size) {
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
		close(fd);
		return NULL;
	}
	void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return NULL;
	*out_size = (size_t)st.st_size;
	return (uint8_t *)p;
}

static uint16_t rd16_le(const uint8_t *p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint16_t rd16_be(const uint8_t *p) {
	return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}
static uint32_t rd32_le(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd32_be(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Minimal EXIF orientation reader (tag 0x0112) without linking libexif. */
static void parse_jpeg_exif_orientation(const uint8_t *data, size_t len,
                                        int *rot, bool *flip_h) {
	*rot = 0;
	*flip_h = false;
	if (len < 4 || data[0] != 0xFF || data[1] != 0xD8)
		return;
	size_t pos = 2;
	while (pos + 4 <= len) {
		if (data[pos] != 0xFF)
			return;
		while (pos < len && data[pos] == 0xFF)
			pos++;
		if (pos >= len)
			return;
		uint8_t marker = data[pos++];
		if (marker == 0xDA || marker == 0xD9) /* SOS / EOI */
			return;
		if (pos + 2 > len)
			return;
		uint16_t seg_len = rd16_be(data + pos);
		if (seg_len < 2 || pos + seg_len > len)
			return;
		if (marker == 0xE1 && seg_len >= 16 &&
		    memcmp(data + pos + 2, "Exif\0\0", 6) == 0) {
			const uint8_t *tiff = data + pos + 8;
			size_t tlen = (size_t)seg_len - 8;
			bool le;
			if (tlen < 8)
				return;
			if (tiff[0] == 'I' && tiff[1] == 'I')
				le = true;
			else if (tiff[0] == 'M' && tiff[1] == 'M')
				le = false;
			else
				return;
			uint32_t ifd_off = le ? rd32_le(tiff + 4) : rd32_be(tiff + 4);
			if (ifd_off > tlen - 2)
				return;
			uint16_t count = le ? rd16_le(tiff + ifd_off) : rd16_be(tiff + ifd_off);
			size_t ent = ifd_off + 2;
			for (uint16_t i = 0; i < count && ent + 12 <= tlen; i++, ent += 12) {
				uint16_t tag = le ? rd16_le(tiff + ent) : rd16_be(tiff + ent);
				if (tag == 0x0112) {
					uint16_t val = le ? rd16_le(tiff + ent + 8) : rd16_be(tiff + ent + 8);
					switch (val) {
					case 2: *rot = 0;   *flip_h = true;  break;
					case 3: *rot = 180; *flip_h = false; break;
					case 4: *rot = 180; *flip_h = true;  break;
					case 5: *rot = 90;  *flip_h = true;  break;
					case 6: *rot = 90;  *flip_h = false; break;
					case 7: *rot = 270; *flip_h = true;  break;
					case 8: *rot = 270; *flip_h = false; break;
					default: break;
					}
					return;
				}
			}
			return;
		}
		pos += seg_len;
	}
}

/* Apply EXIF orientation (1..8) once on load so portrait photos hit the fast
 * horizontal cache-friendly renderer path at full speed. */
static void apply_exif_orientation(struct kimv_image *img) {
	if (img->exif_rot == 0 && !img->exif_flip_h)
		return;
	int sw = img->w, sh = img->h;
	int bpp = (int)img->fmt;
	bool swap_wh = (img->exif_rot == 90 || img->exif_rot == 270);
	int dw = swap_wh ? sh : sw;
	int dh = swap_wh ? sw : sh;

	size_t nbytes = 0;
	uint8_t *dst = alloc_pixels(dw, dh, bpp, &nbytes);
	if (!dst)
		return;

	const uint8_t *src = img->pixels;
	size_t sstride = (size_t)sw * (size_t)bpp;
	size_t dstride = (size_t)dw * (size_t)bpp;
	int rot = img->exif_rot;
	bool fliph = img->exif_flip_h;

	for (int sy = 0; sy < sh; sy++) {
		const uint8_t *srow = src + (size_t)sy * sstride;
		for (int sx = 0; sx < sw; sx++) {
			int tx = fliph ? (sw - 1 - sx) : sx;
			int dx, dy;
			if (rot == 90)       { dx = sh - 1 - sy; dy = tx; }
			else if (rot == 180) { dx = sw - 1 - tx; dy = sh - 1 - sy; }
			else if (rot == 270) { dx = sy;          dy = sw - 1 - tx; }
			else                 { dx = tx;          dy = sy; }
			uint8_t *dp = dst + (size_t)dy * dstride + (size_t)dx * (size_t)bpp;
			const uint8_t *sp = srow + (size_t)sx * (size_t)bpp;
			dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
			if (bpp == 4) dp[3] = sp[3];
		}
	}

	munmap(img->pixels, img->pixels_bytes);
	img->pixels = dst;
	img->pixels_bytes = nbytes;
	img->w = dw;
	img->h = dh;
	if (swap_wh) {
		int tmp = img->orig_w;
		img->orig_w = img->orig_h;
		img->orig_h = tmp;
	}
	img->exif_rot = 0;
	img->exif_flip_h = false;
}

static bool load_jpeg(struct kimv_image *img, const uint8_t *data, size_t size,
                      int target_w, int target_h) {
	tjhandle tj = tjInitDecompress();
	if (!tj)
		return false;

	int orig_w = 0, orig_h = 0, subsamp = 0, colorspace = 0;
	if (tjDecompressHeader3(tj, data, (unsigned long)size,
	                        &orig_w, &orig_h, &subsamp, &colorspace) != 0) {
		tjDestroy(tj);
		return false;
	}

	int exif_rot = 0;
	bool exif_flip_h = false;
	parse_jpeg_exif_orientation(data, size, &exif_rot, &exif_flip_h);
	bool swap_wh = (exif_rot == 90 || exif_rot == 270);
	int eff_tw = swap_wh ? target_h : target_w;
	int eff_th = swap_wh ? target_w : target_h;

	int dec_w = orig_w;
	int dec_h = orig_h;
	bool downscaled = false;

	/* Use TurboJPEG DCT scaling when opening huge JPEGs to drastically cut RAM. */
	if (eff_tw > 0 && eff_th > 0) {
		int num_sf = 0;
		tjscalingfactor *sfs = tjGetScalingFactors(&num_sf);
		if (sfs && num_sf > 0) {
			int best_w = orig_w, best_h = orig_h;
			for (int i = 0; i < num_sf; i++) {
				if (sfs[i].num > sfs[i].denom)
					continue;
				int sw = TJSCALED(orig_w, sfs[i]);
				int sh = TJSCALED(orig_h, sfs[i]);
				if ((sw >= eff_tw || sh >= eff_th) &&
				    (uint64_t)sw * sh < (uint64_t)best_w * best_h) {
					best_w = sw;
					best_h = sh;
				}
			}
			dec_w = best_w;
			dec_h = best_h;
			downscaled = (dec_w < orig_w || dec_h < orig_h);
		}
	}

	size_t bytes = 0;
	uint8_t *pix = alloc_pixels(dec_w, dec_h, KIMV_PIX_BGR24, &bytes);
	if (!pix) {
		tjDestroy(tj);
		return false;
	}

	if (tjDecompress2(tj, data, (unsigned long)size, pix, dec_w,
	                  dec_w * 3, dec_h, TJPF_BGR, TJFLAG_FASTDCT) != 0) {
		munmap(pix, bytes);
		tjDestroy(tj);
		return false;
	}
	tjDestroy(tj);

	img->pixels = pix;
	img->pixels_bytes = bytes;
	img->w = dec_w;
	img->h = dec_h;
	img->orig_w = orig_w;
	img->orig_h = orig_h;
	img->fmt = KIMV_PIX_BGR24;
	img->is_downscaled = downscaled;
	img->exif_rot = exif_rot;
	img->exif_flip_h = exif_flip_h;
	apply_exif_orientation(img);
	return true;
}

struct png_mem_reader {
	const uint8_t *data;
	size_t size;
	size_t pos;
};

static void png_read_mem(png_structp png, png_bytep out, png_size_t len) {
	struct png_mem_reader *r = (struct png_mem_reader *)png_get_io_ptr(png);
	if (r->pos + len > r->size)
		png_error(png, "truncated PNG");
	memcpy(out, r->data + r->pos, len);
	r->pos += len;
}

static bool load_png(struct kimv_image *img, const uint8_t *data, size_t size) {
	png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png)
		return false;
	png_infop info = png_create_info_struct(png);
	if (!info) {
		png_destroy_read_struct(&png, NULL, NULL);
		return false;
	}

	uint8_t *volatile pix = NULL;
	size_t volatile bytes = 0;
	png_bytep *volatile rows = NULL;

	if (setjmp(png_jmpbuf(png))) {
		free(rows);
		if (pix)
			munmap(pix, bytes);
		png_destroy_read_struct(&png, &info, NULL);
		return false;
	}

	struct png_mem_reader reader = { data, size, 0 };
	png_set_read_fn(png, &reader, png_read_mem);
	png_read_info(png, info);

	png_uint_32 w = png_get_image_width(png, info);
	png_uint_32 h = png_get_image_height(png, info);
	int bit_depth = png_get_bit_depth(png, info);
	int color_type = png_get_color_type(png, info);

	if (bit_depth == 16)
		png_set_strip_16(png);
	if (color_type == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
		png_set_expand_gray_1_2_4_to_8(png);
	if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
		png_set_gray_to_rgb(png);

	bool has_alpha = (color_type & PNG_COLOR_MASK_ALPHA) != 0 ||
	                 png_get_valid(png, info, PNG_INFO_tRNS) != 0;
	if (png_get_valid(png, info, PNG_INFO_tRNS))
		png_set_tRNS_to_alpha(png);

	png_set_bgr(png);
	png_read_update_info(png, info);

	int bpp = has_alpha ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
	size_t local_bytes = 0;
	uint8_t *local_pix = alloc_pixels((int)w, (int)h, bpp, &local_bytes);
	if (!local_pix)
		png_error(png, "alloc failed");
	pix = local_pix;
	bytes = local_bytes;

	png_bytep *local_rows = malloc(sizeof(png_bytep) * h);
	if (!local_rows)
		png_error(png, "row alloc failed");
	rows = local_rows;

	size_t stride = (size_t)w * (size_t)bpp;
	for (png_uint_32 y = 0; y < h; y++)
		local_rows[y] = local_pix + y * stride;

	png_read_image(png, local_rows);
	png_read_end(png, NULL);

	free(local_rows);
	png_destroy_read_struct(&png, &info, NULL);

	img->pixels = local_pix;
	img->pixels_bytes = local_bytes;
	img->w = img->orig_w = (int)w;
	img->h = img->orig_h = (int)h;
	img->fmt = has_alpha ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
	return true;
}

static bool load_webp(struct kimv_image *img, uint8_t *file_map, size_t size,
                      bool *took_file_map) {
	WebPBitstreamFeatures feat;
	if (WebPGetFeatures(file_map, size, &feat) != VP8_STATUS_OK)
		return false;

	if (!feat.has_animation) {
		int bpp = feat.has_alpha ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
		size_t bytes = 0;
		uint8_t *pix = alloc_pixels(feat.width, feat.height, bpp, &bytes);
		if (!pix)
			return false;
		int stride = feat.width * bpp;
		uint8_t *res = feat.has_alpha
			? WebPDecodeBGRAInto(file_map, size, pix, bytes, stride)
			: WebPDecodeBGRInto(file_map, size, pix, bytes, stride);
		if (!res) {
			munmap(pix, bytes);
			return false;
		}
		img->pixels = pix;
		img->pixels_bytes = bytes;
		img->w = img->orig_w = feat.width;
		img->h = img->orig_h = feat.height;
		img->fmt = feat.has_alpha ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
		return true;
	}

	/* Animated WebP: stream one frame at a time without buffering all frames. */
	WebPAnimDecoderOptions opt;
	WebPAnimDecoderOptionsInit(&opt);
	opt.color_mode = MODE_BGRA;
	opt.use_threads = 1;

	WebPData wdata = { file_map, size };
	WebPAnimDecoder *dec = WebPAnimDecoderNew(&wdata, &opt);
	if (!dec)
		return false;

	WebPAnimInfo info;
	if (!WebPAnimDecoderGetInfo(dec, &info)) {
		WebPAnimDecoderDelete(dec);
		return false;
	}

	uint8_t *buf = NULL;
	int ts = 0;
	if (!WebPAnimDecoderGetNext(dec, &buf, &ts)) {
		WebPAnimDecoderDelete(dec);
		return false;
	}

	struct kimv_anim *anim = calloc(1, sizeof(*anim));
	if (!anim) {
		WebPAnimDecoderDelete(dec);
		return false;
	}
	anim->kind = ANIM_WEBP;
	anim->file_map = file_map;
	anim->file_size = size;
	anim->webp_dec = dec;
	anim->webp_prev_ts = ts;
	*took_file_map = true;

	img->pixels = buf; /* owned by WebPAnimDecoder */
	img->pixels_bytes = 0;
	img->w = img->orig_w = (int)info.canvas_width;
	img->h = img->orig_h = (int)info.canvas_height;
	img->fmt = KIMV_PIX_BGRA32;
	img->is_animated = info.frame_count > 1;
	img->playing = img->is_animated;
	img->frame_delay_ms = ts > 0 ? ts : 100;
	img->anim = anim;
	return true;
}

static nsgif_bitmap_t *gif_bm_create(int w, int h) {
	struct gif_bitmap *bm = malloc(sizeof(*bm));
	if (!bm)
		return NULL;
	bm->buf = alloc_pixels(w, h, 4, &bm->bytes);
	if (!bm->buf) {
		free(bm);
		return NULL;
	}
	return bm;
}

static void gif_bm_destroy(nsgif_bitmap_t *bitmap) {
	struct gif_bitmap *bm = (struct gif_bitmap *)bitmap;
	if (!bm)
		return;
	if (bm->buf)
		munmap(bm->buf, bm->bytes);
	free(bm);
}

static uint8_t *gif_bm_get_buffer(nsgif_bitmap_t *bitmap) {
	return ((struct gif_bitmap *)bitmap)->buf;
}

static const nsgif_bitmap_cb_vt gif_vt = {
	.create = gif_bm_create,
	.destroy = gif_bm_destroy,
	.get_buffer = gif_bm_get_buffer,
};

static bool load_gif(struct kimv_image *img, uint8_t *file_map, size_t size,
                     bool *took_file_map) {
	nsgif_t *gif = NULL;
	if (nsgif_create(&gif_vt, NSGIF_BITMAP_FMT_B8G8R8A8, &gif) != NSGIF_OK)
		return false;

	nsgif_data_scan(gif, size, file_map);
	nsgif_data_complete(gif);

	const nsgif_info_t *info = nsgif_get_info(gif);
	if (!info || info->width == 0 || info->height == 0 || info->frame_count == 0) {
		nsgif_destroy(gif);
		return false;
	}

	nsgif_rect_t area;
	uint32_t delay_cs = 0, frame_idx = 0;
	if (nsgif_frame_prepare(gif, &area, &delay_cs, &frame_idx) != NSGIF_OK) {
		nsgif_destroy(gif);
		return false;
	}

	nsgif_bitmap_t *bm = NULL;
	if (nsgif_frame_decode(gif, frame_idx, &bm) != NSGIF_OK || !bm) {
		nsgif_destroy(gif);
		return false;
	}

	struct kimv_anim *anim = calloc(1, sizeof(*anim));
	if (!anim) {
		nsgif_destroy(gif);
		return false;
	}
	anim->kind = ANIM_GIF;
	anim->file_map = file_map;
	anim->file_size = size;
	anim->gif = gif;
	*took_file_map = true;

	img->pixels = ((struct gif_bitmap *)bm)->buf; /* owned by nsgif */
	img->pixels_bytes = 0;
	img->w = img->orig_w = (int)info->width;
	img->h = img->orig_h = (int)info->height;
	img->fmt = KIMV_PIX_BGRA32;
	img->is_animated = info->frame_count > 1;
	img->playing = img->is_animated;
	img->frame_delay_ms = (delay_cs == NSGIF_INFINITE || delay_cs == 0)
		? 100 : (int)(delay_cs * 10);
	img->anim = anim;
	return true;
}

/* Built-in zero-dep QOI decoder (spec v1.0). */
static bool load_qoi(struct kimv_image *img, const uint8_t *data, size_t size) {
	if (size < 22 || memcmp(data, "qoif", 4) != 0)
		return false;
	uint32_t w = rd32_be(data + 4);
	uint32_t h = rd32_be(data + 8);
	uint8_t channels = data[12];
	if ((channels != 3 && channels != 4) || w == 0 || h == 0)
		return false;

	int bpp = (channels == 4) ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
	size_t bytes = 0;
	uint8_t *pix = alloc_pixels((int)w, (int)h, bpp, &bytes);
	if (!pix)
		return false;

	uint8_t index[64][4];
	memset(index, 0, sizeof(index));
	uint8_t r = 0, g = 0, b = 0, a = 255;
	size_t p = 14, end = size - 8;
	int run = 0;
	size_t total = (size_t)w * (size_t)h;

	for (size_t i = 0; i < total; i++) {
		if (run > 0) {
			run--;
		} else if (p < end) {
			uint8_t b1 = data[p++];
			if (b1 == 0xFE && p + 3 <= end) {
				r = data[p++]; g = data[p++]; b = data[p++];
			} else if (b1 == 0xFF && p + 4 <= end) {
				r = data[p++]; g = data[p++]; b = data[p++]; a = data[p++];
			} else if ((b1 & 0xC0) == 0x00) {
				int idx = b1 & 0x3F;
				r = index[idx][0]; g = index[idx][1];
				b = index[idx][2]; a = index[idx][3];
			} else if ((b1 & 0xC0) == 0x40) {
				r += (uint8_t)(((b1 >> 4) & 3) - 2);
				g += (uint8_t)(((b1 >> 2) & 3) - 2);
				b += (uint8_t)((b1 & 3) - 2);
			} else if ((b1 & 0xC0) == 0x80 && p < end) {
				uint8_t b2 = data[p++];
				int vg = (b1 & 0x3F) - 32;
				r += (uint8_t)(vg - 8 + ((b2 >> 4) & 0x0F));
				g += (uint8_t)vg;
				b += (uint8_t)(vg - 8 + (b2 & 0x0F));
			} else if ((b1 & 0xC0) == 0xC0) {
				run = (b1 & 0x3F);
			}
			int hash = (r * 3 + g * 5 + b * 7 + a * 11) & 63;
			index[hash][0] = r; index[hash][1] = g;
			index[hash][2] = b; index[hash][3] = a;
		}
		uint8_t *dst = pix + i * (size_t)bpp;
		dst[0] = b; dst[1] = g; dst[2] = r;
		if (bpp == 4)
			dst[3] = a;
	}

	img->pixels = pix;
	img->pixels_bytes = bytes;
	img->w = img->orig_w = (int)w;
	img->h = img->orig_h = (int)h;
	img->fmt = (bpp == 4) ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
	return true;
}

/* Built-in uncompressed 24/32-bit BMP decoder. */
/* shortcut: only supports BI_RGB 24/32-bit BMP, add RLE/palette/bitfields if needed */
static bool load_bmp(struct kimv_image *img, const uint8_t *data, size_t size) {
	if (size < 54 || data[0] != 'B' || data[1] != 'M')
		return false;
	uint32_t pix_off = rd32_le(data + 10);
	uint32_t dib_size = rd32_le(data + 14);
	if (dib_size < 40 || pix_off >= size)
		return false;
	int32_t w = (int32_t)rd32_le(data + 18);
	int32_t h_raw = (int32_t)rd32_le(data + 22);
	uint16_t bpp_in = rd16_le(data + 28);
	uint32_t comp = rd32_le(data + 30);
	if (w <= 0 || h_raw == 0 || comp != 0 || (bpp_in != 24 && bpp_in != 32))
		return false;

	bool top_down = h_raw < 0;
	int h = top_down ? -h_raw : h_raw;
	int src_bpp = bpp_in / 8;
	size_t src_stride = ((size_t)w * (size_t)src_bpp + 3u) & ~3u;
	if (pix_off + src_stride * (size_t)h > size)
		return false;

	size_t bytes = 0;
	uint8_t *pix = alloc_pixels(w, h, src_bpp, &bytes);
	if (!pix)
		return false;

	size_t dst_stride = (size_t)w * (size_t)src_bpp;
	for (int y = 0; y < h; y++) {
		int sy = top_down ? y : (h - 1 - y);
		memcpy(pix + (size_t)y * dst_stride,
		       data + pix_off + (size_t)sy * src_stride, dst_stride);
	}

	img->pixels = pix;
	img->pixels_bytes = bytes;
	img->w = img->orig_w = w;
	img->h = img->orig_h = h;
	img->fmt = (src_bpp == 4) ? KIMV_PIX_BGRA32 : KIMV_PIX_BGR24;
	return true;
}

/* Built-in Farbfeld decoder ("farbfeld" + BE u32 w,h + BE u16 RGBA). */
static bool load_farbfeld(struct kimv_image *img, const uint8_t *data, size_t size) {
	if (size < 16 || memcmp(data, "farbfeld", 8) != 0)
		return false;
	uint32_t w = rd32_be(data + 8);
	uint32_t h = rd32_be(data + 12);
	uint64_t expected = 16ULL + (uint64_t)w * (uint64_t)h * 8ULL;
	if (w == 0 || h == 0 || expected > size)
		return false;

	size_t bytes = 0;
	uint8_t *pix = alloc_pixels((int)w, (int)h, KIMV_PIX_BGRA32, &bytes);
	if (!pix)
		return false;

	size_t total = (size_t)w * (size_t)h;
	const uint8_t *src = data + 16;
	for (size_t i = 0; i < total; i++, src += 8) {
		uint8_t *dst = pix + i * 4;
		dst[0] = src[4]; /* B high byte */
		dst[1] = src[2]; /* G high byte */
		dst[2] = src[0]; /* R high byte */
		dst[3] = src[6]; /* A high byte */
	}

	img->pixels = pix;
	img->pixels_bytes = bytes;
	img->w = img->orig_w = (int)w;
	img->h = img->orig_h = (int)h;
	img->fmt = KIMV_PIX_BGRA32;
	return true;
}

static bool pnm_next_int(const uint8_t *data, size_t size, size_t *pos, int *out) {
	while (*pos < size) {
		if (data[*pos] == '#') {
			while (*pos < size && data[*pos] != '\n')
				(*pos)++;
		} else if (isspace(data[*pos])) {
			(*pos)++;
		} else {
			break;
		}
	}
	if (*pos >= size || !isdigit(data[*pos]))
		return false;
	int v = 0;
	while (*pos < size && isdigit(data[*pos])) {
		v = v * 10 + (data[(*pos)++] - '0');
		if (v > 1000000)
			return false;
	}
	*out = v;
	return true;
}

/* Built-in Netpbm (P5 binary gray, P6 binary RGB, P3 ASCII RGB). */
static bool load_pnm(struct kimv_image *img, const uint8_t *data, size_t size) {
	if (size < 7 || data[0] != 'P')
		return false;
	char kind = (char)data[1];
	if (kind != '3' && kind != '5' && kind != '6')
		return false;
	size_t pos = 2;
	int w = 0, h = 0, maxval = 0;
	if (!pnm_next_int(data, size, &pos, &w) ||
	    !pnm_next_int(data, size, &pos, &h) ||
	    !pnm_next_int(data, size, &pos, &maxval))
		return false;
	if (w <= 0 || h <= 0 || maxval <= 0 || maxval > 255)
		return false;
	if (pos >= size || !isspace(data[pos]))
		return false;
	pos++;

	size_t bytes = 0;
	uint8_t *pix = alloc_pixels(w, h, KIMV_PIX_BGR24, &bytes);
	if (!pix)
		return false;

	size_t total = (size_t)w * (size_t)h;
	if (kind == '6') {
		if (pos + total * 3 > size) {
			munmap(pix, bytes);
			return false;
		}
		const uint8_t *s = data + pos;
		for (size_t i = 0; i < total; i++, s += 3) {
			pix[i * 3 + 0] = (uint8_t)(s[2] * 255 / maxval);
			pix[i * 3 + 1] = (uint8_t)(s[1] * 255 / maxval);
			pix[i * 3 + 2] = (uint8_t)(s[0] * 255 / maxval);
		}
	} else if (kind == '5') {
		if (pos + total > size) {
			munmap(pix, bytes);
			return false;
		}
		const uint8_t *s = data + pos;
		for (size_t i = 0; i < total; i++) {
			uint8_t v = (uint8_t)(s[i] * 255 / maxval);
			pix[i * 3 + 0] = v;
			pix[i * 3 + 1] = v;
			pix[i * 3 + 2] = v;
		}
	} else {
		for (size_t i = 0; i < total; i++) {
			int r, g, b;
			if (!pnm_next_int(data, size, &pos, &r) ||
			    !pnm_next_int(data, size, &pos, &g) ||
			    !pnm_next_int(data, size, &pos, &b)) {
				munmap(pix, bytes);
				return false;
			}
			pix[i * 3 + 0] = (uint8_t)(b * 255 / maxval);
			pix[i * 3 + 1] = (uint8_t)(g * 255 / maxval);
			pix[i * 3 + 2] = (uint8_t)(r * 255 / maxval);
		}
	}

	img->pixels = pix;
	img->pixels_bytes = bytes;
	img->w = img->orig_w = w;
	img->h = img->orig_h = h;
	img->fmt = KIMV_PIX_BGR24;
	return true;
}

bool image_load(struct kimv_image *img, const char *path, int target_w, int target_h) {
	memset(img, 0, sizeof(*img));
	size_t size = 0;
	uint8_t *data = map_file(path, &size);
	if (!data)
		return false;

	bool ok = false;
	bool took_map = false;

	/* Dispatch by magic bytes rather than trusting file extension. */
	if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
		ok = load_jpeg(img, data, size, target_w, target_h);
	} else if (size >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
		ok = load_png(img, data, size);
	} else if (size >= 12 && memcmp(data, "RIFF", 4) == 0 &&
	           memcmp(data + 8, "WEBP", 4) == 0) {
		ok = load_webp(img, data, size, &took_map);
	} else if (size >= 6 && (memcmp(data, "GIF87a", 6) == 0 ||
	                         memcmp(data, "GIF89a", 6) == 0)) {
		ok = load_gif(img, data, size, &took_map);
	} else if (size >= 4 && memcmp(data, "qoif", 4) == 0) {
		ok = load_qoi(img, data, size);
	} else if (size >= 2 && data[0] == 'B' && data[1] == 'M') {
		ok = load_bmp(img, data, size);
	} else if (size >= 8 && memcmp(data, "farbfeld", 8) == 0) {
		ok = load_farbfeld(img, data, size);
	} else if (size >= 3 && data[0] == 'P' &&
	           (data[1] == '3' || data[1] == '5' || data[1] == '6')) {
		ok = load_pnm(img, data, size);
	}

	if (!took_map)
		munmap(data, size);
	if (!ok)
		memset(img, 0, sizeof(*img));
	return ok;
}

bool image_upgrade_fullres(struct kimv_image *img, const char *path) {
	if (!img->is_downscaled || !path)
		return false;
	struct kimv_image full;
	if (!image_load(&full, path, 0, 0))
		return false;
	image_free(img);
	*img = full;
	return true;
}

bool image_next_frame(struct kimv_image *img) {
	if (!img->anim || !img->is_animated)
		return false;

	if (img->anim->kind == ANIM_GIF) {
		nsgif_t *gif = img->anim->gif;
		nsgif_rect_t area;
		uint32_t delay_cs = 0, frame_idx = 0;
		nsgif_error err = nsgif_frame_prepare(gif, &area, &delay_cs, &frame_idx);
		if (err == NSGIF_ERR_ANIMATION_END) {
			nsgif_reset(gif);
			err = nsgif_frame_prepare(gif, &area, &delay_cs, &frame_idx);
		}
		if (err != NSGIF_OK)
			return false;
		nsgif_bitmap_t *bm = NULL;
		if (nsgif_frame_decode(gif, frame_idx, &bm) != NSGIF_OK || !bm)
			return false;
		img->pixels = ((struct gif_bitmap *)bm)->buf;
		img->frame_delay_ms = (delay_cs == NSGIF_INFINITE || delay_cs == 0)
			? 100 : (int)(delay_cs * 10);
		return true;
	}

	if (img->anim->kind == ANIM_WEBP) {
		WebPAnimDecoder *dec = img->anim->webp_dec;
		if (!WebPAnimDecoderHasMoreFrames(dec)) {
			WebPAnimDecoderReset(dec);
			img->anim->webp_prev_ts = 0;
		}
		uint8_t *buf = NULL;
		int ts = 0;
		if (!WebPAnimDecoderGetNext(dec, &buf, &ts))
			return false;
		int delta = ts - img->anim->webp_prev_ts;
		img->anim->webp_prev_ts = ts;
		img->pixels = buf;
		img->frame_delay_ms = delta > 0 ? delta : 100;
		return true;
	}

	return false;
}

void image_free(struct kimv_image *img) {
	if (!img)
		return;
	if (img->anim) {
		if (img->anim->kind == ANIM_GIF && img->anim->gif)
			nsgif_destroy(img->anim->gif);
		else if (img->anim->kind == ANIM_WEBP && img->anim->webp_dec)
			WebPAnimDecoderDelete(img->anim->webp_dec);
		if (img->anim->file_map)
			munmap(img->anim->file_map, img->anim->file_size);
		free(img->anim);
	}
	if (img->pixels && img->pixels_bytes > 0)
		munmap(img->pixels, img->pixels_bytes);
	memset(img, 0, sizeof(*img));
}

bool image_has_supported_ext(const char *path) {
	const char *dot = strrchr(path, '.');
	if (!dot || dot[1] == '\0')
		return false;
	dot++;
	static const char *const exts[] = {
		"jpg", "jpeg", "jpe", "jfif",
		"png", "webp", "gif", "bmp", "qoi",
		"ppm", "pgm", "pnm", "ff",
	};
	for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
		if (strcasecmp(dot, exts[i]) == 0)
			return true;
	}
	return false;
}
