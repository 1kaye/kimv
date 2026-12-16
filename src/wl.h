#ifndef KIMV_WL_H
#define KIMV_WL_H

#include "render.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct kimv_wl;

struct kimv_wl_callbacks {
	void (*on_key)(void *ud, xkb_keysym_t sym, uint32_t utf32, bool ctrl, bool alt, bool shift);
	void (*on_pointer_drag)(void *ud, double dx, double dy);
	void (*on_pointer_scroll)(void *ud, double delta, double px, double py);
	void (*on_drop)(void *ud, const char *data, size_t len);
	void (*on_resize)(void *ud, int phys_w, int phys_h, int scale_120);
	void (*on_close)(void *ud);
};

struct kimv_wl *wl_create(const char *app_id, const char *title, int init_w, int init_h,
                          bool fullscreen, bool enable_dnd,
                          const struct kimv_wl_callbacks *cbs, void *ud);
void wl_destroy(struct kimv_wl *wl);

int  wl_get_fd(struct kimv_wl *wl);
bool wl_is_configured(const struct kimv_wl *wl);
bool wl_can_draw(const struct kimv_wl *wl);
bool wl_needs_flush(const struct kimv_wl *wl);
int  wl_phys_width(const struct kimv_wl *wl);
int  wl_phys_height(const struct kimv_wl *wl);
int  wl_scale_120(const struct kimv_wl *wl);
bool wl_is_fullscreen(const struct kimv_wl *wl);
void wl_set_title(struct kimv_wl *wl, const char *title);
void wl_set_fullscreen(struct kimv_wl *wl, bool fs);
bool wl_export_toplevel(struct kimv_wl *wl, char *out, size_t out_sz);
void wl_unexport_toplevel(struct kimv_wl *wl);

bool wl_present(struct kimv_wl *wl, const struct kimv_image *img, const struct kimv_view *view,
                const struct kimv_overlay_style *ov, const char *ov_text,
                bool cmd_active, const char *cmd_text, int cmd_cursor);

bool wl_prepare_read(struct kimv_wl *wl);
bool wl_finish_read(struct kimv_wl *wl, bool readable, bool writable);
int  wl_next_repeat_ms(struct kimv_wl *wl);
void wl_process_repeat(struct kimv_wl *wl);

#endif
