#ifndef KIMV_FONT_HEADER_H
#define KIMV_FONT_HEADER_H

#include <stdint.h>

#define KIMV_FONT_W 8
#define KIMV_FONT_H 16

/* Draw a translucent bar and 8x16 monospace ASCII text into a premultiplied
 * ARGB8888 (or opaque XRGB8888) buffer (pitch == buf_w). scale clamped [1,16]. */
void font_draw_bar(uint32_t *buf, int buf_w, int buf_h, int y_top, int scale,
                   const char *text, int cursor_pos, uint32_t fg_rgb,
                   uint8_t fg_alpha, uint32_t bg_rgb, uint8_t bg_alpha);
#endif
