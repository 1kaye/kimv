#ifndef KIMV_IMAGE_H
#define KIMV_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum kimv_pixfmt {
	KIMV_PIX_XRGB32 = 0, /* 4 Bpp [B, G, R, 0xFF], WL_SHM_FORMAT_XRGB8888 */
	KIMV_PIX_ARGB32 = 1, /* 4 Bpp premultiplied [B, G, R, A], WL_SHM_FORMAT_ARGB8888 */
};

struct kimv_anim;

struct kimv_image {
	uint8_t *pixels;      /* memfd mmap'd 4-Bpp buffer (or owned by anim) */
	size_t pixels_bytes;  /* >0 if pixels/shm_fd are owned by kimv_image */
	int shm_fd;           /* >=0 memfd for zero-copy wl_shm (static images), else -1 */
	uint64_t gen;         /* monotonic generation id bumped on load/upgrade/frame */
	int w, h, orig_w, orig_h;
	enum kimv_pixfmt fmt;
	int exif_rot;         /* 0, 90, 180, 270 CW degrees from EXIF */
	bool exif_flip_h, is_downscaled, is_animated, playing;
	int frame_delay_ms;
	struct kimv_anim *anim;
};

bool image_load(struct kimv_image *img, const char *path, int target_w, int target_h);
bool image_upgrade_fullres(struct kimv_image *img, const char *path);
bool image_next_frame(struct kimv_image *img);
void image_free(struct kimv_image *img);
bool image_has_supported_ext(const char *path);

#endif
