#ifndef MEDIA_UI_H
#define MEDIA_UI_H
#include "ff.h"
#include "lvgl.h"
#include "media_storage.h"

#ifndef PLAYER_LIGHT_UI
#define PLAYER_LIGHT_UI 0
#endif

#define PLAYER_UI_WIDTH 800
#define PLAYER_UI_HEIGHT 480
#define COVER_SIZE 280
#define DISC_ART_SIZE 216
#define PLAYER_TAB_HEIGHT 52
#define SPECTRUM_WIDTH 784
unsigned cover_decode(const TCHAR *track, SemaphoreHandle_t storage_lock);
const lv_img_dsc_t *cover_make_record_background(void);
void cover_paint_record(lv_event_t *event);
void cover_rotate(lv_obj_t *image, unsigned angle);
void cover_show(lv_obj_t *image, lv_obj_t *art, lv_obj_t *placeholder, int loaded, int record);
void spectrum_init(void);
void spectrum_reset(void);
void spectrum_enable(int enable);
void spectrum_feed(const short *samples, unsigned count, unsigned rate);
lv_obj_t *spectrum_create(lv_obj_t *parent);
void spectrum_update(void);
void display_blit(const lv_area_t *area, const lv_color_t *pixels);
void screen_debug_init(void);
int screen_debug_service(void);
#endif
