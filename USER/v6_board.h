
#ifndef V6_BOARD_H
#define V6_BOARD_H
#include "sys.h"
#include "lvgl.h"
#define V6_FB0 ((lv_color_t *)0xC0000000UL)
#define V6_FB1 ((lv_color_t *)0xC0100000UL)
#define V6_FONT_BASE 0xC0500000UL
#define V6_LIBRARY_BASE 0xC0E00000UL
#define V6_SDRAM_END 0xC1000000UL
extern volatile uint32_t v6_frames;
uint32_t v6_panel_refresh_tenths(void);
void bsp_InitExtSDRAM(void);
int v6_sdram_check(void);
void v6_display_init(void);
void v6_display_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels);
void v6_display_wait(lv_disp_drv_t *drv);
const lv_color_t *v6_front_buffer(void);
void v6_touch_init(void);
int v6_touch_read(uint16_t *x, uint16_t *y);
void v6_bus_lock(void);
void v6_bus_unlock(void);
#endif
