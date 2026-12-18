#include "config.h"
#include <kbit.h>
#include "image.h"
#include "list.h"
#include "render.h"

#include <assert.h>
#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <webp/encode.h>

static void write_file_bytes(const char *path, const uint8_t *buf, size_t n) {
	FILE *f = fopen(path, "wb");
	assert(f != NULL);
	assert(fwrite(buf, 1, n, f) == n);
	fclose(f);
}

static void make_test_png(const char *path, int w, int h, bool alpha) {
	FILE *f = fopen(path, "wb");
	assert(f != NULL);
	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	png_infop info = png_create_info_struct(png);
	assert(png && info);
	png_init_io(png, f);
	png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8,
	             alpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB,
	             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png, info);

	int ch = alpha ? 4 : 3;
	uint8_t *row = malloc((size_t)w * (size_t)ch);
	assert(row != NULL);
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			row[x * ch + 0] = 200; /* R */
			row[x * ch + 1] = 100; /* G */
			row[x * ch + 2] = 50;  /* B */
			if (alpha) row[x * ch + 3] = 128;
		}
		png_write_row(png, row);
	}
	png_write_end(png, NULL);
	free(row);
	png_destroy_write_struct(&png, &info);
	fclose(f);
}

static void make_test_jpeg(const char *path, int w, int h) {
	uint8_t *rgb = malloc((size_t)w * (size_t)h * 3);
	assert(rgb != NULL);
	for (int i = 0; i < w * h; i++) {
		rgb[i * 3 + 0] = 220; /* R */
		rgb[i * 3 + 1] = 40;  /* G */
		rgb[i * 3 + 2] = 20;  /* B */
	}
	tjhandle tj = tjInitCompress();
	assert(tj != NULL);
	unsigned char *jpeg_buf = NULL;
	unsigned long jpeg_size = 0;
	assert(tjCompress2(tj, rgb, w, 0, h, TJPF_RGB, &jpeg_buf, &jpeg_size,
	                   TJSAMP_420, 90, 0) == 0);
	write_file_bytes(path, jpeg_buf, jpeg_size);
	tjFree(jpeg_buf);
	tjDestroy(tj);
	free(rgb);
}

static void make_test_webp(const char *path, int w, int h) {
	uint8_t *rgb = malloc((size_t)w * (size_t)h * 3);
	assert(rgb != NULL);
	for (int i = 0; i < w * h; i++) {
		rgb[i * 3 + 0] = 30;  /* R */
		rgb[i * 3 + 1] = 180; /* G */
		rgb[i * 3 + 2] = 90;  /* B */
	}
	uint8_t *out = NULL;
	size_t sz = WebPEncodeLosslessRGB(rgb, w, h, w * 3, &out);
	assert(sz > 0 && out != NULL);
	write_file_bytes(path, out, sz);
	WebPFree(out);
	free(rgb);
}

static void make_test_ppm(const char *path, int w, int h) {
	FILE *f = fopen(path, "wb");
	assert(f != NULL);
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (int i = 0; i < w * h; i++) {
		uint8_t px[3] = { 10, 20, 240 };
		assert(fwrite(px, 1, 3, f) == 3);
	}
	fclose(f);
}

static void make_test_bmp(const char *path, int w, int h) {
	uint32_t stride = ((uint32_t)w * 3u + 3u) & ~3u;
	uint32_t img_sz = stride * (uint32_t)h;
	uint32_t fsz = 54 + img_sz;
	uint8_t *buf = calloc(1, fsz);
	assert(buf != NULL);
	buf[0] = 'B'; buf[1] = 'M';
	memcpy(buf + 2, &fsz, 4);
	uint32_t off = 54, dib = 40;
	memcpy(buf + 10, &off, 4);
	memcpy(buf + 14, &dib, 4);
	int32_t iw = w, ih = h;
	memcpy(buf + 18, &iw, 4);
	memcpy(buf + 22, &ih, 4);
	uint16_t planes = 1, bpp = 24;
	memcpy(buf + 26, &planes, 2);
	memcpy(buf + 28, &bpp, 2);
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			uint8_t *p = buf + 54 + y * stride + x * 3;
			p[0] = 0x11; p[1] = 0x22; p[2] = 0xEE; /* BGR */
		}
	}
	write_file_bytes(path, buf, fsz);
	free(buf);
}

static void make_test_farbfeld(const char *path, int w, int h) {
	size_t sz = 16 + (size_t)w * (size_t)h * 8;
	uint8_t *buf = calloc(1, sz);
	assert(buf != NULL);
	memcpy(buf, "farbfeld", 8);
	buf[8] = (uint8_t)(w >> 24); buf[9] = (uint8_t)(w >> 16);
	buf[10] = (uint8_t)(w >> 8); buf[11] = (uint8_t)w;
	buf[12] = (uint8_t)(h >> 24); buf[13] = (uint8_t)(h >> 16);
	buf[14] = (uint8_t)(h >> 8); buf[15] = (uint8_t)h;
	for (int i = 0; i < w * h; i++) {
		uint8_t *p = buf + 16 + i * 8;
		p[0] = 0xAA; p[2] = 0xBB; p[4] = 0xCC; p[6] = 0xFF;
	}
	write_file_bytes(path, buf, sz);
	free(buf);
}

static void make_test_qoi(const char *path) {
	/* Valid 2x1 RGB QOI: pixel 0 = (255,0,0), pixel 1 = (0,255,0) */
	const uint8_t qoi[] = {
		'q','o','i','f',
		0,0,0,2, 0,0,0,1,
		3, 0,
		0xFE, 255, 0, 0,
		0xFE, 0, 255, 0,
		0,0,0,0,0,0,0,1
	};
	write_file_bytes(path, qoi, sizeof(qoi));
}

static void make_test_gif(const char *path) {
	/* Minimal valid 2-frame 1x1 animated GIF89a */
	const uint8_t gif[] = {
		'G','I','F','8','9','a',
		1,0, 1,0, 0x80, 0, 0,
		255,0,0,  0,0,255,       /* global palette: idx 0=red, idx 1=blue */
		0x21,0xFF,11,'N','E','T','S','C','A','P','E','2','.','0',3,1,0,0,0,
		0x21,0xF9,4,0x04,5,0,0,0, /* frame 0 delay = 5cs (50ms) */
		0x2C,0,0,0,0,1,0,1,0,0,
		2, 2, 0x44, 0x01, 0,     /* LZW code for idx 0 */
		0x21,0xF9,4,0x04,8,0,0,0, /* frame 1 delay = 8cs (80ms) */
		0x2C,0,0,0,0,1,0,1,0,0,
		2, 2, 0x4C, 0x01, 0,     /* LZW code for idx 1 */
		0x3B
	};
	write_file_bytes(path, gif, sizeof(gif));
}

static void test_decoders(const char *dir) {
	char p[256];
	struct kimv_image img;

	/* PNG opaque -> XRGB32 (4-Bpp memfd zero-copy) */
	snprintf(p, sizeof(p), "%s/a.png", dir);
	make_test_png(p, 32, 24, false);
	assert(image_load(&img, p, 0, 0));
	assert(img.w == 32 && img.h == 24 && img.fmt == KIMV_PIX_XRGB32 && img.shm_fd >= 0 && img.gen > 0);
	assert(img.pixels[0] == 50 && img.pixels[1] == 100 && img.pixels[2] == 200);
	image_free(&img);

	/* PNG with alpha -> ARGB32 premultiplied */
	snprintf(p, sizeof(p), "%s/alpha.png", dir);
	make_test_png(p, 16, 16, true);
	assert(image_load(&img, p, 0, 0));
	assert(img.fmt == KIMV_PIX_ARGB32 && img.shm_fd >= 0 && img.pixels[3] == 128);
	assert(img.pixels[0] == 25 && img.pixels[1] == 50 && img.pixels[2] == 100);
	image_free(&img);

	/* Large JPEG -> DCT downscale + fullres upgrade */
	snprintf(p, sizeof(p), "%s/big.jpg", dir);
	make_test_jpeg(p, 1600, 1200);
	assert(image_load(&img, p, 400, 300));
	assert(img.orig_w == 1600 && img.orig_h == 1200);
	assert(img.is_downscaled && img.w < 1600 && img.w >= 400);
	assert(img.fmt == KIMV_PIX_XRGB32 && img.shm_fd >= 0);
	uint64_t g0 = img.gen;
	assert(image_upgrade_fullres(&img, p));
	assert(!img.is_downscaled && img.w == 1600 && img.h == 1200 && img.gen > g0);
	image_free(&img);

	/* WebP lossless */
	snprintf(p, sizeof(p), "%s/w.webp", dir);
	make_test_webp(p, 20, 10);
	assert(image_load(&img, p, 0, 0));
	assert(img.w == 20 && img.h == 10 && img.fmt == KIMV_PIX_XRGB32 && img.shm_fd >= 0);
	assert(img.pixels[0] == 90 && img.pixels[1] == 180 && img.pixels[2] == 30);
	image_free(&img);

	/* PPM */
	snprintf(p, sizeof(p), "%s/c.ppm", dir);
	make_test_ppm(p, 8, 6);
	assert(image_load(&img, p, 0, 0));
	assert(img.w == 8 && img.h == 6 && img.fmt == KIMV_PIX_XRGB32 && img.pixels[0] == 240 && img.pixels[2] == 10);
	image_free(&img);

	/* BMP */
	snprintf(p, sizeof(p), "%s/d.bmp", dir);
	make_test_bmp(p, 7, 5);
	assert(image_load(&img, p, 0, 0));
	assert(img.w == 7 && img.h == 5 && img.fmt == KIMV_PIX_XRGB32 && img.pixels[0] == 0x11 && img.pixels[2] == 0xEE);
	image_free(&img);

	/* Farbfeld */
	snprintf(p, sizeof(p), "%s/e.ff", dir);
	make_test_farbfeld(p, 4, 4);
	assert(image_load(&img, p, 0, 0));
	assert(img.w == 4 && img.h == 4 && img.fmt == KIMV_PIX_ARGB32);
	assert(img.pixels[0] == 0xCC && img.pixels[1] == 0xBB && img.pixels[2] == 0xAA && img.pixels[3] == 0xFF);
	image_free(&img);

	/* QOI */
	snprintf(p, sizeof(p), "%s/f.qoi", dir);
	make_test_qoi(p);
	assert(image_load(&img, p, 0, 0));
	assert(img.w == 2 && img.h == 1 && img.fmt == KIMV_PIX_XRGB32);
	assert(img.pixels[2] == 255 && img.pixels[5] == 255);
	image_free(&img);

	/* Animated GIF */
	snprintf(p, sizeof(p), "%s/anim.gif", dir);
	make_test_gif(p);
	assert(image_load(&img, p, 0, 0));
	assert(img.is_animated && img.w == 1 && img.h == 1 && img.shm_fd == -1);
	assert(img.pixels[2] == 255 && img.pixels[0] == 0); /* frame 0: red */
	uint64_t ag0 = img.gen;
	assert(image_next_frame(&img));
	assert(img.gen > ag0 && img.pixels[0] == 255 && img.pixels[2] == 0); /* frame 1: blue */
	image_free(&img);

	/* Corrupt / truncated file must fail cleanly */
	snprintf(p, sizeof(p), "%s/bad.png", dir);
	const uint8_t junk[] = "\x89PNG\r\n\x1a\nCORRUPT";
	write_file_bytes(p, junk, sizeof(junk));
	assert(!image_load(&img, p, 0, 0));

	printf("[PASS] decoders (PNG, JPEG+DCT+upgrade, WebP, GIF anim, BMP, QOI, PPM, Farbfeld)\n");
}

static void test_renderer(const char *dir) {
	char p[256];
	snprintf(p, sizeof(p), "%s/a.png", dir);
	struct kimv_image img;
	assert(image_load(&img, p, 0, 0));

	struct kimv_view view;
	view_init(&view);
	view.bg_rgb = 0x102030u;

	int W = 128, H = 96;
	uint32_t *fb = calloc((size_t)W * (size_t)H, sizeof(uint32_t));
	assert(fb != NULL);

	/* Full fit + verify panning works even when image fits inside window */
	view.scaling = KIMV_SCALE_FULL;
	view_reset(&view, &img, W, H);
	assert(fabs(view.scale - 4.0) < 1e-6);
	view_pan(&view, 40.0, -30.0);
	view_clamp_pan(&view, &img, W, H);
	assert(fabs(view.pan_x - 40.0) < 1e-6 && fabs(view.pan_y - (-30.0)) < 1e-6);
	/* Excessive pan clamps so >=16px stays visible */
	view_pan(&view, 5000.0, 0.0);
	view_clamp_pan(&view, &img, W, H);
	assert(view.pan_x < 5000.0 && view.pan_x > 100.0);
	view_reset(&view, &img, W, H);

	/* Nearest + bilinear + 90 deg rotation + overlay + cmd bar */
	struct kimv_overlay_style ov = {
		.visible = true, .position_bottom = false,
		.text_rgb = 0xFFFFFF, .text_alpha = 0xFF,
		.bg_rgb = 0x000000, .bg_alpha = 0xC3, .font_scale = 1,
	};
	view.upscaling = KIMV_UPSCALE_NEAREST;
	render_frame(fb, W, H, &img, &view, &ov, "[1/1] 32x24 a.png", true, ":quit", 5);
	/* Center pixel should match image color (R=200, G=100, B=50) */
	uint32_t cpx = fb[(H / 2) * W + (W / 2)];
	assert((cpx & 0xFFFFFFu) == ((200u << 16) | (100u << 8) | 50u));

	/* Rotate 90 and crop */
	view.rotation = 90.0;
	view.scaling = KIMV_SCALE_CROP;
	view.upscaling = KIMV_UPSCALE_LINEAR;
	view.bg_checks = true;
	view_reset(&view, &img, W, H);
	render_frame(fb, W, H, &img, &view, &ov, "rotated", false, NULL, -1);

	/* Exercise multi-threaded bilinear fast path (>= 131072 pixels) */
	int LW = 640, LH = 480;
	uint32_t *lfb = calloc((size_t)LW * (size_t)LH, sizeof(uint32_t));
	assert(lfb != NULL);
	view.rotation = 0.0;
	view.scaling = KIMV_SCALE_FULL;
	view.upscaling = KIMV_UPSCALE_LINEAR;
	view_reset(&view, &img, LW, LH);
	render_frame(lfb, LW, LH, &img, &view, NULL, NULL, false, NULL, -1);
	uint32_t lcpx = lfb[(LH / 2) * LW + (LW / 2)];
	assert((lcpx & 0xFFFFFFu) == ((200u << 16) | (100u << 8) | 50u));
	free(lfb);

	/* Verify view_wl_transform and view_calc_viewport */
	view.rotation = 90.0;
	view.scaling = KIMV_SCALE_FULL;
	view.upscaling = KIMV_UPSCALE_LINEAR;
	view_reset(&view, &img, W, H);
	assert(view_wl_transform(&view, &img) == 1);
	struct kimv_viewport vp = view_calc_viewport(&view, &img, W, H, 120);
	assert(vp.visible && !vp.needs_cpu && vp.wl_transform == 1);
	assert(vp.dst_x >= 0 && vp.dst_y >= 0 && vp.dst_x + vp.dst_w <= W && vp.dst_y + vp.dst_h <= H);
	view.rotation = 15.0;
	assert(view_wl_transform(&view, &img) == -1);
	vp = view_calc_viewport(&view, &img, W, H, 120);
	assert(vp.visible && vp.needs_cpu);

	free(fb);
	image_free(&img);
	printf("[PASS] renderer (scaling, viewporter, nearest/bilinear, rotation, checks, overlay, cmd bar)\n");
}

static int split_count = 0;
static char split_out[4][64];
static void split_cb(const char *cmd, void *ud) {
	(void)ud;
	if (split_count < 4)
		snprintf(split_out[split_count], 64, "%s", cmd);
	split_count++;
}

static void test_config_and_list(const char *dir) {
	struct kimv_config cfg;
	config_init(&cfg);
	assert(cfg.drag_and_drop == true);
	assert(cfg.file_dialog == true);
	assert(cfg.browse_directory == false);
	const char *toml =
		"# TOML test config\n"
		"[options] # inline comment\n"
		"background = \"checks\" # checkerboard\n"
		"scaling_mode = 'shrink'\n"
		"initial_pan = [25, 75]\n"
		"overlay = true\n"
		"loop_input = false\n"
		"drag_and_drop = false\n"
		"file_dialog = false\n"
		"browse_directory = true\n"
		"[aliases]\n"
		"bye = \"quit\"\n"
		"[binds]\n"
		"gg = \"goto 1\"\n"
		"\"<Ctrl+r>\" = \"rotate by 90\"\n";
	assert(config_load_string(&cfg, toml));
	assert(cfg.bg_checks == true);
	assert(cfg.scaling == KIMV_SCALE_SHRINK);
	assert(fabs(cfg.init_pan_x - 0.25) < 1e-6 && fabs(cfg.init_pan_y - 0.75) < 1e-6);
	assert(cfg.overlay.visible == true);
	assert(cfg.loop_input == false);
	assert(cfg.drag_and_drop == false);
	assert(cfg.file_dialog == false);
	assert(cfg.browse_directory == true);
	assert(strcmp(config_resolve_alias(&cfg, "bye"), "quit") == 0);

	/* Ensure shipped assets/config.toml parses cleanly */
	struct kimv_config shipped;
	config_init(&shipped);
	assert(config_load_file(&shipped, "assets/config.toml"));
	assert(shipped.drag_and_drop == true && shipped.file_dialog == true && shipped.browse_directory == false);
	config_add_default_binds(&shipped);
	const char *ctrl_o = NULL;
	assert(config_match_key(&shipped, "<Ctrl+o>", &ctrl_o) == KEY_MATCH_EXACT &&
	       strcmp(ctrl_o, "open_dialog") == 0);
	config_free(&shipped);

	/* Key sequence matching */
	const char *cmd = NULL;
	assert(config_match_key(&cfg, "g", &cmd) == KEY_MATCH_PREFIX);
	assert(config_match_key(&cfg, "gg", &cmd) == KEY_MATCH_EXACT);
	assert(strcmp(cmd, "goto 1") == 0);
	assert(config_match_key(&cfg, "<Ctrl+r>", &cmd) == KEY_MATCH_EXACT);

	/* Key formatting */
	char kbuf[64];
	assert(config_format_key(XKB_KEY_r, true, false, false, kbuf, sizeof(kbuf)));
	assert(strcmp(kbuf, "<Ctrl+r>") == 0);
	assert(config_format_key(XKB_KEY_Left, false, false, false, kbuf, sizeof(kbuf)));
	assert(strcmp(kbuf, "<Left>") == 0);
	assert(config_format_key(XKB_KEY_q, false, false, false, kbuf, sizeof(kbuf)));
	assert(strcmp(kbuf, "q") == 0);

	/* Command splitting honoring quotes */
	split_count = 0;
	config_split_commands("pan 10 0; exec echo \"a;b\"; quit", split_cb, NULL);
	assert(split_count == 3);
	assert(strcmp(split_out[0], "pan 10 0") == 0);
	assert(strcmp(split_out[1], "exec echo \"a;b\"") == 0);
	assert(strcmp(split_out[2], "quit") == 0);

	/* Variable expansion */
	struct kimv_vars vars = {
		.pid = 42, .current_file = "photo.jpg", .scaling_mode = "full",
		.current_index = 2, .file_count = 10, .width = 1920, .height = 1080,
		.scale_pct = 75,
	};
	char out[256];
	config_expand_vars("[${imv_current_index}/${imv_file_count}] $imv_width x $kimv_height $imv_current_file",
	                   &vars, out, sizeof(out));
	assert(strcmp(out, "[2/10] 1920 x 1080 photo.jpg") == 0);

	/* File list traversal */
	struct kimv_list list;
	list_init(&list);
	list_add_path(&list, dir, false);
	assert(list.count >= 6);
	assert(list_goto(&list, -1));
	assert(list.cur == list.count - 1);
	assert(list_move(&list, 1)); /* loops back to 0 */
	assert(list.cur == 0);
	list.loop_input = false;
	assert(!list_move(&list, -1));
	assert(list_remove_index(&list, 0));

	/* Drag-and-drop URI list parsing (file://, localhost, %20 spaces, comments) */
	char space_path[256];
	snprintf(space_path, sizeof(space_path), "%s/my photo.png", dir);
	make_test_png(space_path, 4, 4, false);
	char uri_payload[1024];
	snprintf(uri_payload, sizeof(uri_payload),
	         "# comment line\r\nfile://%s/my%%20photo.png\r\nfile://localhost%s/a.png\r\n",
	         dir, dir);
	struct kimv_list dlist;
	list_init(&dlist);
	assert(list_add_uri_list(&dlist, uri_payload, strlen(uri_payload), false) == 2);
	assert(strcmp(dlist.items[0], space_path) == 0);
	list_free(&dlist);
	unlink(space_path);

	/* browse_directory sibling loading: opening 1 photo loads folder & selects it */
	char single_path[256];
	snprintf(single_path, sizeof(single_path), "%s/c.ppm", dir);
	struct kimv_list slist;
	list_init(&slist);
	list_add_with_siblings(&slist, single_path, false);
	assert(slist.count >= 6);
	assert(strcmp(list_current(&slist), single_path) == 0);
	assert(list_move(&slist, 1));
	assert(strcmp(list_current(&slist), single_path) != 0);
	list_free(&slist);

	list_free(&list);
	config_free(&cfg);
	printf("[PASS] config, keybinds, command splitter, var expansion, and file list\n");
}

int main(void) {
	char tmpl[] = "/tmp/kimv-test-XXXXXX";
	char *dir = mkdtemp(tmpl);
	assert(dir != NULL);

	test_decoders(dir);
	test_renderer(dir);
	test_config_and_list(dir);

	/* Cleanup temp files */
	const char *files[] = {
		"a.png", "alpha.png", "big.jpg", "w.webp", "c.ppm",
		"d.bmp", "e.ff", "f.qoi", "anim.gif", "bad.png"
	};
	char p[256];
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(p, sizeof(p), "%s/%s", dir, files[i]);
		unlink(p);
	}
	render_shutdown();
	rmdir(dir);
	printf("All kimv tests passed.\n");
	return 0;
}
