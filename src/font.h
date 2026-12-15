#ifndef KIMV_FONT_HEADER_H
#define KIMV_FONT_HEADER_H

#include <stdint.h>

#define KIMV_FONT_W 8
#define KIMV_FONT_H 16

/* Draw a translucent background bar and crisp monospace ASCII text into an
 * XRGB8888 buffer (pitch in pixels == buf_w).
 * scale >= 1 multiplies glyph size cleanly for HiDPI.
 * cursor_pos >= 0 draws a vertical block cursor at that character index. */
void font_draw_bar(uint32_t *buf, int buf_w, int buf_h,
                   int y_top, int scale,
                   const char *text, int cursor_pos,
                   uint32_t fg_rgb, uint8_t fg_alpha,
                   uint32_t bg_rgb, uint8_t bg_alpha);

#endif
