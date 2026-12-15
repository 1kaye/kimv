#ifndef KIMV_WL_H
#define KIMV_WL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct kimv_wl;

struct kimv_wl_callbacks {
	void (*on_key)(void *ud, xkb_keysym_t sym, uint32_t utf32,
	               bool ctrl, bool alt, bool shift);
	void (*on_pointer_drag)(void *ud, double dx, double dy);
	void (*on_pointer_scroll)(void *ud, double delta, double px, double py);
	void (*on_drop)(void *ud, const char *data, size_t len);
	void (*on_resize)(void *ud, int phys_w, int phys_h, int scale_120);
	void (*on_close)(void *ud);
};

struct kimv_wl *wl_create(const char *app_id, const char *title,
                          int init_w, int init_h, bool fullscreen, bool enable_dnd,
                          const struct kimv_wl_callbacks *cbs, void *ud);
void wl_destroy(struct kimv_wl *wl);

int  wl_get_fd(struct kimv_wl *wl);
bool wl_is_configured(const struct kimv_wl *wl);
bool wl_frame_pending(const struct kimv_wl *wl);
int  wl_phys_width(const struct kimv_wl *wl);
int  wl_phys_height(const struct kimv_wl *wl);
int  wl_scale_120(const struct kimv_wl *wl);
bool wl_is_fullscreen(const struct kimv_wl *wl);

void wl_set_title(struct kimv_wl *wl, const char *title);
void wl_set_fullscreen(struct kimv_wl *wl, bool fs);

/* Acquire an XRGB8888 SHM pixel buffer for the current physical window size.
 * Returns NULL if all slots are busy or window isn't ready. */
uint32_t *wl_begin_frame(struct kimv_wl *wl, int *out_w, int *out_h);
/* Commit the buffer acquired by wl_begin_frame(). */
void wl_end_frame(struct kimv_wl *wl);

/* Canonical Wayland poll integration: call wl_prepare_read before poll(),
 * then wl_finish_read(wl, readable) after poll(). Returns false if display died. */
bool wl_prepare_read(struct kimv_wl *wl);
bool wl_finish_read(struct kimv_wl *wl, bool readable);
/* Returns ms until next key repeat (or -1 if no key is repeating). */
int  wl_next_repeat_ms(struct kimv_wl *wl);
void wl_process_repeat(struct kimv_wl *wl);

#endif
