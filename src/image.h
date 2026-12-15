#ifndef KIMV_IMAGE_H
#define KIMV_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum kimv_pixfmt {
	KIMV_PIX_BGR24 = 3,
	KIMV_PIX_BGRA32 = 4,
};

struct kimv_anim;

struct kimv_image {
	uint8_t *pixels;      /* mmap-allocated pixel buffer (or owned by anim) */
	size_t pixels_bytes;  /* >0 if pixels is owned & munmap'd by kimv_image */
	int w, h;             /* decoded buffer dimensions */
	int orig_w, orig_h;   /* full original image dimensions */
	enum kimv_pixfmt fmt; /* BGR24 (opaque, 3 Bpp) or BGRA32 (alpha, 4 Bpp) */
	int exif_rot;         /* 0, 90, 180, 270 clockwise degrees from EXIF */
	bool exif_flip_h;     /* horizontal flip from EXIF */
	bool is_downscaled;   /* true if JPEG was DCT-downscaled for low RAM */
	bool is_animated;
	bool playing;
	int frame_delay_ms;   /* current frame delay in ms */
	struct kimv_anim *anim;
};

/* Load image from path. If target_w/target_h > 0, JPEGs may DCT-downscale
 * to the smallest factor >= target size to save RAM and decode time. */
bool image_load(struct kimv_image *img, const char *path, int target_w, int target_h);

/* If img was DCT-downscaled, reload at full 1:1 resolution. */
bool image_upgrade_fullres(struct kimv_image *img, const char *path);

/* Advance animated GIF/WebP by one frame in place. Returns true if updated. */
bool image_next_frame(struct kimv_image *img);

/* Free all pixel buffers and decoder state, returning RAM to the OS. */
void image_free(struct kimv_image *img);

/* Quick extension check used when recursively scanning directories. */
bool image_has_supported_ext(const char *path);

#endif
