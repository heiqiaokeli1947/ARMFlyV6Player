#ifndef LYRICS_H
#define LYRICS_H
#include "media_storage.h"
#include "lvgl.h"

void lyrics_preload_font(void);
void lyrics_init_fonts(void);
const lv_font_t *lyrics_name_font(void);
void lyrics_cache_track_name(const char *name);
void lyrics_create(lv_obj_t *parent);
void lyrics_load(const TCHAR *track, SemaphoreHandle_t storage_lock);
void lyrics_update(uint32_t milliseconds);

#endif
