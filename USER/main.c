#include "player.h"
#include "media_ui.h"
#include "lyrics.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "queue.h"
#include "perf.h"
#include "delay.h"
#include "usart.h"
#include "v6_board.h"


#include "malloc.h"
#include "wm8978.h"
#include "ff.h"
#include "lvgl.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define LIBRARY_BYTES (V6_SDRAM_END - V6_LIBRARY_BASE)
#define LIBRARY_PAGE_SIZE 128
#define LIBRARY_ROW_HEIGHT 48
#define LIBRARY_ROWS 10
#define COVER_INDEX_BITS 20
#define COVER_INDEX_MASK ((1u << COVER_INDEX_BITS) - 1)
#define DRAW_ROWS 16
#define PLAYER_TAB_COUNT 4
#define PERFORMANCE_BAR_HEIGHT 28
#define TOUCH_PERIOD_MS 10
#define TOUCH_QUEUE_LENGTH 64
#define SWIPE_MIN_PIXELS 48
#define SWIPE_ANIMATION_MS 240
#define DISC_FRAME_MS (2 * LV_DISP_DEF_REFR_PERIOD)
#define DISC_REVOLUTION_MS 15000u
static FATFS sd;
/* The offset table grows up and UTF-16 names grow down within this region. */
static uint32_t *const track_offsets = (uint32_t *)V6_LIBRARY_BASE;
static uint32_t name_cursor = LIBRARY_BYTES;
static DIR music_dir;
static int scanning, library_full, library_error;
static unsigned library_page;
static lv_obj_t *library_list, *library_spacer, *library_summary, *library_prev, *library_next;
static lv_obj_t *library_rows[LIBRARY_ROWS];
static unsigned library_row_track[LIBRARY_ROWS];
static const TCHAR *music_path = L"0:/MUSIC/";
static lv_obj_t *cover_image, *record_art, *cover_placeholder, *record_ring;
static lv_obj_t *artist, *seek_slider, *elapsed_label, *duration_label, *volume_label, *mode_icon, *mode_one;
static int record_mode = 1, artwork_ready, seek_dragging;
static uint32_t seek_request = UINT32_MAX, disc_tick, disc_phase_ms;
static unsigned disc_angle, play_mode, volume_level = 35;
static uint32_t random_state = 0x385ab19du;
enum { PLAY_ORDER, PLAY_RANDOM, PLAY_REPEAT_ONE, PLAY_MODE_COUNT };
static lv_obj_t *bass_switch, *bass_slider, *bass_value;
static unsigned count, current;
static int requested = -1, loaded_lyrics = -1, selected_track;
static uint32_t cover_job, displayed_cover_job;
static volatile uint32_t finished_cover_job;
static volatile int finished_cover_ok;
static TaskHandle_t cover_handle;
static StaticTask_t cover_tcb;
#define COVER_STACK 1024
volatile uint32_t track_cover_cycles, track_lyrics_cycles, track_start_cycles;
static lv_obj_t *tabs, *performance_label;
volatile int debug_tab_request = -1;
volatile uint32_t lcd_last_pixels, lcd_last_cycles;
static int volume_request = -1;
static lv_obj_t *title, *status, *play_label, *eq_values[5], *eq_slider[5];
static lv_disp_draw_buf_t draw;
static lv_disp_drv_t display;
static lv_indev_drv_t input;
static SemaphoreHandle_t player_lock;
static StaticSemaphore_t player_lock_storage;
typedef struct {
    lv_point_t point;
    uint8_t pressed;
} TouchSample;
static QueueHandle_t touch_queue;
static StaticQueue_t touch_queue_control;
static uint8_t touch_queue_storage[TOUCH_QUEUE_LENGTH * sizeof(TouchSample)];
static StaticTask_t audio_tcb, ui_tcb, touch_tcb, idle_tcb;
static StackType_t touch_stack[256];
static int swipe_tab_request = -1;
static int swipe_in_progress;
static StackType_t idle_stack[configMINIMAL_STACK_SIZE];
volatile uint32_t perf_max_cycles[PERF_COUNT];
volatile UBaseType_t audio_stack_free, ui_stack_free;
#define AUDIO_STACK 1536
#define UI_STACK 2048

void vApplicationGetIdleTaskMemory(StaticTask_t **tcb, StackType_t **stack,
                                   configSTACK_DEPTH_TYPE *size)
{
    *tcb = &idle_tcb;
    *stack = idle_stack;
    *size = configMINIMAL_STACK_SIZE;
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    (void)name;
    configASSERT(0);
}

void runtime_stats_timer_init(void)
{
    RCC_ClocksTypeDef clocks;
    uint32_t timer_clock;
    RCC_GetClocksFreq(&clocks);
    timer_clock = clocks.PCLK1_Frequency;
    if (timer_clock != clocks.HCLK_Frequency) timer_clock *= 2u;
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_TIM5, ENABLE);
    RCC_APB1PeriphClockLPModeCmd(RCC_APB1Periph_TIM5, ENABLE);
    TIM5->PSC = timer_clock / 10000u - 1u;
    TIM5->ARR = UINT32_MAX;
    TIM5->EGR = TIM_EGR_UG;
    TIM5->CR1 = TIM_CR1_CEN;
}

void vApplicationIdleHook(void)
{
    __WFI();
}

static void audio_task(void *arg)
{
    uint32_t start;
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(player_lock, portMAX_DELAY);
        start = DWT->CYCCNT;
        player_pump();
        perf_end(PERF_AUDIO, start);
        xSemaphoreGive(player_lock);
        audio_stack_free = uxTaskGetStackHighWaterMark(NULL);
    }
}

static void touch_task(void *arg)
{
    TouchSample sample = {{0, 0}, 0}, previous = {{0, 0}, 0}, discarded;
    (void)arg;
    for (;;) {
        sample.pressed = v6_touch_read((uint16_t *)&sample.point.x, (uint16_t *)&sample.point.y);
        if (!sample.pressed) sample.point = previous.point;
        if (sample.pressed != previous.pressed || sample.point.x != previous.point.x ||
            sample.point.y != previous.point.y) {
            if (xQueueSend(touch_queue, &sample, 0) != pdPASS) {
                xQueueReceive(touch_queue, &discarded, 0);
                xQueueSend(touch_queue, &sample, 0);
            }
            previous = sample;
        }
        vTaskDelay(pdMS_TO_TICKS(TOUCH_PERIOD_MS));
    }
}

static void read_touch(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    static TouchSample sample;
    static lv_point_t origin;
    static int allow_swipe, swipe_target = -1;
    unsigned was_pressed = sample.pressed;
    int dx, dy, next;
    lv_obj_t *hit;
    (void)drv;
    if (xQueueReceive(touch_queue, &sample, 0) == pdPASS) {
        if (sample.pressed && !was_pressed) {
            origin = sample.point;
            swipe_target = -1;
            hit = lv_indev_search_obj(lv_scr_act(), &origin);
            allow_swipe = origin.y >= PLAYER_TAB_HEIGHT &&
                          (!hit || (!lv_obj_check_type(hit, &lv_slider_class) &&
                                    !lv_obj_check_type(hit, &lv_switch_class)));
        } else if (!sample.pressed && was_pressed) {
            if (swipe_target >= 0) swipe_tab_request = swipe_target;
            swipe_in_progress = 0;
            swipe_target = -1;
        }
        if (sample.pressed && allow_swipe) {
            dx = sample.point.x - origin.x;
            dy = sample.point.y - origin.y;
            if (abs(dy) >= SWIPE_MIN_PIXELS && abs(dy) >= abs(dx)) {
                allow_swipe = 0;
            } else if (abs(dx) >= SWIPE_MIN_PIXELS && abs(dx) >= 2 * abs(dy)) {
                next = (int)lv_tabview_get_tab_act(tabs) + (dx < 0 ? 1 : -1);
                if (next >= 0 && next < PLAYER_TAB_COUNT) swipe_target = next;
                allow_swipe = 0;
                swipe_in_progress = 1;
                lv_indev_wait_release(lv_indev_get_act());
            }
        }
    }
    data->point = sample.point;
    data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = uxQueueMessagesWaiting(touch_queue) != 0;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_font(obj, font, 0);
    return obj;
}

static unsigned random_track(void)
{
    unsigned next;
    if (count <= 1) return current;
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    next = random_state % (count - 1);
    return next >= current ? next + 1 : next;
}

static void turn(lv_event_t *ev)
{
    int step = (int)lv_event_get_user_data(ev);
    if (!count) return;
    if (play_mode == PLAY_RANDOM) requested = random_track();
    else requested = (current + count + step) % count;
}

static void toggle(lv_event_t *ev)
{
    (void)ev;
    if (player_active) player_paused = !player_paused;
    else if (count) requested = current;
}

static void change_mode(lv_event_t *event)
{
    static const char *icons[] = {LV_SYMBOL_LIST, LV_SYMBOL_SHUFFLE, LV_SYMBOL_LOOP};
    (void)event;
    play_mode = (play_mode + 1) % PLAY_MODE_COUNT;
    lv_label_set_text_static(mode_icon, icons[play_mode]);
    if (play_mode == PLAY_REPEAT_ONE) lv_obj_clear_flag(mode_one, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(mode_one, LV_OBJ_FLAG_HIDDEN);
}

static void set_cover_style(void)
{
    if (record_mode) lv_obj_clear_flag(record_ring, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(record_ring, LV_OBJ_FLAG_HIDDEN);
    cover_show(cover_image, record_art, cover_placeholder, artwork_ready, record_mode);
    if (record_mode && artwork_ready) cover_rotate(record_art, disc_angle);
}

static void toggle_cover(lv_event_t *event)
{
    (void)event;
    record_mode = !record_mode;
    disc_tick = lv_tick_get();
    set_cover_style();
}

static void seek_event(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) seek_dragging = player_duration_ms != 0;
    if (code == LV_EVENT_RELEASED && seek_dragging) {
        seek_request = lv_slider_get_value(seek_slider);
        seek_dragging = 0;
    }
    if (code == LV_EVENT_PRESS_LOST) seek_dragging = 0;
}

static void choose(lv_event_t *ev)
{
    unsigned slot = (unsigned)lv_event_get_user_data(ev);
    if (library_row_track[slot] < count) requested = (int)library_row_track[slot];
}

static void set_volume(lv_event_t *ev)
{
    volume_level = lv_slider_get_value(lv_event_get_target(ev));
    volume_request = volume_level;
    lv_label_set_text_fmt(volume_label, "%u%%", (volume_level * 100u + 31u) / 63u);
}

static void equalize(lv_event_t *ev)
{
    unsigned band = (unsigned)lv_event_get_user_data(ev);
    int db = lv_slider_get_value(lv_event_get_target(ev));
    player_eq(band, db);
    lv_label_set_text_fmt(eq_values[band], "%+d dB", db);
}

static void reset_eq(lv_event_t *ev)
{
    unsigned i;
    (void)ev;
    for (i = 0; i < 5; i++) {
        lv_slider_set_value(eq_slider[i], 0, LV_ANIM_OFF);
        player_eq(i, 0);
        lv_label_set_text(eq_values[i], "0 dB");
    }
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, lv_event_cb_t callback, int arg)
{
    lv_obj_t *obj = lv_btn_create(parent);
    lv_obj_t *caption = label(obj, text, LV_FONT_DEFAULT);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_center(caption);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, (void *)arg);
    return caption;
}

static void bass_changed(lv_event_t *event)
{
    int enabled = lv_obj_has_state(bass_switch, LV_STATE_CHECKED);
    int strength = lv_slider_get_value(bass_slider);
    (void)event;
    player_bass_set(enabled, strength);
    lv_label_set_text_fmt(bass_value, "%d%%", strength);
}

static const TCHAR *track_name(unsigned index)
{
    return (const TCHAR *)(V6_LIBRARY_BASE + track_offsets[index]);
}

static void scan_track_batch(unsigned limit)
{
    FILINFO file;
    TCHAR long_name[256], *name, *ext;
    uint32_t bytes;
    FRESULT result;
    if (!scanning || (player_lock && xSemaphoreTake(player_lock, 0) != pdPASS)) return;
    memset(&file, 0, sizeof file);
    file.lfname = long_name;
    file.lfsize = sizeof long_name / sizeof long_name[0];
    while (limit--) {
        result = f_readdir(&music_dir, &file);
        if (result != FR_OK || !file.fname[0]) {
            library_error = result != FR_OK;
            scanning = 0;
            break;
        }
        name = long_name[0] ? long_name : file.fname;
        ext = wcsrchr(name, L'.');
        if ((file.fattrib & AM_DIR) || !ext || wcslen(ext) != 4 ||
            (ext[1] != 'M' && ext[1] != 'm') ||
            (ext[2] != 'P' && ext[2] != 'p') || ext[3] != '3') continue;
        bytes = (wcslen(name) + 1) * sizeof(TCHAR);
        if (bytes > name_cursor || name_cursor - bytes < (count + 1u) * sizeof *track_offsets) {
            library_full = 1;
            scanning = 0;
            break;
        }
        name_cursor -= bytes;
        memcpy((void *)(V6_LIBRARY_BASE + name_cursor), name, bytes);
        track_offsets[count++] = name_cursor;
    }
    if (!scanning) f_closedir(&music_dir);
    if (player_lock) xSemaphoreGive(player_lock);
}

static const char *scan_tracks(void)
{
    FRESULT result;
    if (f_mount(&sd, L"0:", 1) != FR_OK) return "SD card unavailable";
    result = f_opendir(&music_dir, L"0:/MUSIC");
    if (result == FR_NO_PATH || result == FR_NO_FILE) {
        music_path = L"0:/";
        result = f_opendir(&music_dir, music_path);
    }
    if (result != FR_OK) return "Cannot open music directory";
    scanning = 1;
    scan_track_batch(8);
    return count || scanning ? "Select a track" : "No MP3 files found";
}

static void make_track_caption(const TCHAR *name, char *caption, size_t room)
{
    unsigned code;
    while (*name && room >= 5) {
        code = *name++;
        if (code >= 0xd800 && code <= 0xdbff && *name >= 0xdc00 && *name <= 0xdfff) {
            code = 0x10000 + ((code - 0xd800) << 10) + (*name++ - 0xdc00);
        } else if (code >= 0xd800 && code <= 0xdfff) {
            code = 0xfffd;
        }
        if (code < 0x80) {
            *caption++ = (char)code;
            room--;
        } else if (code < 0x800) {
            *caption++ = (char)(0xc0 | (code >> 6));
            *caption++ = (char)(0x80 | (code & 0x3f));
            room -= 2;
        } else if (code < 0x10000) {
            *caption++ = (char)(0xe0 | (code >> 12));
            *caption++ = (char)(0x80 | ((code >> 6) & 0x3f));
            *caption++ = (char)(0x80 | (code & 0x3f));
            room -= 3;
        } else {
            *caption++ = (char)(0xf0 | (code >> 18));
            *caption++ = (char)(0x80 | ((code >> 12) & 0x3f));
            *caption++ = (char)(0x80 | ((code >> 6) & 0x3f));
            *caption++ = (char)(0x80 | (code & 0x3f));
            room -= 4;
        }
    }
    *caption = 0;
}

#define TRACK_CAPTION_BYTES 770
static unsigned library_page_count(void)
{
    unsigned pages = (count + LIBRARY_PAGE_SIZE - 1) / LIBRARY_PAGE_SIZE;
    return pages ? pages : 1;
}

static void layout_library_rows(void)
{
    char caption[TRACK_CAPTION_BYTES];
    int y = lv_obj_get_scroll_y(library_list);
    unsigned first = y > 0 ? (unsigned)y / LIBRARY_ROW_HEIGHT : 0;
    unsigned base = library_page * LIBRARY_PAGE_SIZE;
    unsigned i, row, index, slot;
    lv_obj_t *item;
    for (i = 0; i < LIBRARY_ROWS; i++) {
        row = first + i;
        index = row + base;
        slot = row % LIBRARY_ROWS;
        item = lv_obj_get_parent(library_rows[slot]);
        if (index >= count || row >= LIBRARY_PAGE_SIZE) {
            if (library_row_track[slot] != UINT32_MAX) {
                library_row_track[slot] = UINT32_MAX;
                lv_obj_add_flag(item, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (library_row_track[slot] != index) {
            library_row_track[slot] = index;
            lv_obj_set_y(item, row * LIBRARY_ROW_HEIGHT);
            make_track_caption(track_name(index), caption, sizeof caption);
            lv_label_set_text(library_rows[slot], caption);
            lv_obj_clear_flag(item, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void update_library(void)
{
    unsigned base = library_page * LIBRARY_PAGE_SIZE;
    unsigned rows = count > base ? count - base : 0;
    const char *note = scanning ? "Scanning" : library_full ? "Index full" :
                       library_error ? "SD read error" : "Tracks";
    if (rows > LIBRARY_PAGE_SIZE) rows = LIBRARY_PAGE_SIZE;
    lv_obj_set_height(library_spacer, rows ? rows * LIBRARY_ROW_HEIGHT : 1);
    lv_label_set_text_fmt(library_summary, "%s  %u   |   %u / %u",
                          note, count, library_page + 1, library_page_count());
    if (library_page) lv_obj_clear_state(library_prev, LV_STATE_DISABLED);
    else lv_obj_add_state(library_prev, LV_STATE_DISABLED);
    if (library_page + 1 < library_page_count()) lv_obj_clear_state(library_next, LV_STATE_DISABLED);
    else lv_obj_add_state(library_next, LV_STATE_DISABLED);
    layout_library_rows();
}

static void library_scroll(lv_event_t *event)
{
    (void)event;
    layout_library_rows();
}

static void library_turn(lv_event_t *event)
{
    unsigned i;
    int page = (int)library_page + (int)lv_event_get_user_data(event);
    if (page < 0 || (unsigned)page >= library_page_count()) return;
    library_page = (unsigned)page;
    lv_obj_scroll_to_y(library_list, 0, LV_ANIM_OFF);
    for (i = 0; i < LIBRARY_ROWS; i++) {
        library_row_track[i] = UINT32_MAX;
        lv_obj_add_flag(lv_obj_get_parent(library_rows[i]), LV_OBJ_FLAG_HIDDEN);
    }
    update_library();
}

static void create_library(lv_obj_t *library)
{
    lv_obj_t *footer, *item;
    unsigned i;
    lv_obj_set_style_pad_all(library, 0, 0);
    lv_obj_clear_flag(library, LV_OBJ_FLAG_SCROLLABLE);
    library_list = lv_obj_create(library);
    lv_obj_remove_style_all(library_list);
    lv_obj_set_size(library_list, LV_PCT(100), PLAYER_UI_HEIGHT - PERFORMANCE_BAR_HEIGHT - PLAYER_TAB_HEIGHT - 46);
    lv_obj_set_scroll_dir(library_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(library_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_clear_flag(library_list, LV_OBJ_FLAG_SCROLL_CHAIN);
    library_spacer = lv_obj_create(library_list);
    lv_obj_remove_style_all(library_spacer);
    lv_obj_clear_flag(library_spacer, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(library_spacer, 1);
    for (i = 0; i < LIBRARY_ROWS; i++) {
        library_row_track[i] = UINT32_MAX;
        library_rows[i] = button(library_list, "", choose, i);
        item = lv_obj_get_parent(library_rows[i]);
        lv_obj_set_pos(item, 8, 0);
        lv_obj_set_size(item, PLAYER_UI_WIDTH - 24, LIBRARY_ROW_HEIGHT - 4);
        lv_obj_add_flag(item, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(library_rows[i], LV_PCT(96));
        lv_obj_set_style_text_font(library_rows[i], lyrics_name_font(), 0);
        lv_label_set_long_mode(library_rows[i], LV_LABEL_LONG_DOT);
    }
    lv_obj_add_event_cb(library_list, library_scroll, LV_EVENT_SCROLL, NULL);
    footer = lv_obj_create(library);
    lv_obj_remove_style_all(footer);
    lv_obj_clear_flag(footer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(footer, LV_PCT(100), 46);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, 0);
    library_prev = lv_obj_get_parent(button(footer, LV_SYMBOL_LEFT, library_turn, -1));
    library_next = lv_obj_get_parent(button(footer, LV_SYMBOL_RIGHT, library_turn, 1));
    lv_obj_set_size(library_prev, 54, 36);
    lv_obj_set_size(library_next, 54, 36);
    lv_obj_align(library_prev, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_align(library_next, LV_ALIGN_RIGHT_MID, -12, 0);
    library_summary = label(footer, "", LV_FONT_DEFAULT);
    lv_obj_center(library_summary);
    update_library();
}

static void show_track_title(unsigned index)
{
    char caption[TRACK_CAPTION_BYTES];
    char *extension;
    make_track_caption(track_name(index), caption, sizeof caption);
    extension = strrchr(caption, '.');
    if (extension) *extension = 0;
    lv_label_set_text(title, selected_track && player_title[0] ? player_title : caption);
    lv_label_set_text(artist, selected_track && player_artist[0] ? player_artist : "");
}

static void update_performance(lv_timer_t *timer)
{
    static TickType_t previous_tick;
    static uint32_t previous_frames, previous_time, previous_idle;
    static int sampled;
    TickType_t tick = xTaskGetTickCount();
    uint32_t frames = v6_frames, time = TIM5->CNT, idle = ulTaskGetIdleRunTimeCounter();
    uint32_t elapsed = time - previous_time, idle_delta = idle - previous_idle;
    TickType_t ticks = tick - previous_tick;
    uint32_t panel = v6_panel_refresh_tenths();
    uint32_t fps, cpu;
    lv_mem_monitor_t memory;
    char line[130];
    (void)timer;

    fps = sampled && ticks ? (uint32_t)((uint64_t)(frames - previous_frames) *
                                      configTICK_RATE_HZ * 10u / ticks) : 0;
    cpu = sampled && elapsed && idle_delta < elapsed ?
          (uint32_t)((uint64_t)(elapsed - idle_delta) * 100u / elapsed) : 0;
    previous_frames = frames;
    previous_tick = tick;
    previous_time = time;
    previous_idle = idle;
    if (!sampled) {
        sampled = 1;
        return;
    }
    lv_mem_monitor(&memory);
    lv_snprintf(line, sizeof line,
                "Panel %u.%u Hz   |   UI %u.%u FPS   |   CPU %u%%   |   RAM pools: SDRAM %u%% / CCM %u%% / SRAM %u%% / LVGL %u%%",
                (unsigned)(panel / 10), (unsigned)(panel % 10),
                (unsigned)(fps / 10), (unsigned)(fps % 10), (unsigned)cpu,
                (unsigned)my_mem_perused(SRAMEX), (unsigned)my_mem_perused(SRAMCCM),
                (unsigned)my_mem_perused(SRAMIN), (unsigned)memory.used_pct);
    if (strcmp(lv_label_get_text(performance_label), line))
        lv_label_set_text(performance_label, line);
}

static void tab_scroll_begin(lv_event_t *event)
{
    lv_anim_t *animation = lv_event_get_param(event);
    if (animation) lv_anim_set_time(animation, SWIPE_ANIMATION_MS);
}

static lv_obj_t *plain_panel(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(panel, x, y);
    lv_obj_set_size(panel, w, h);
    return panel;
}

static void update_progress(void)
{
    char time[20];
    uint32_t duration = player_duration_ms;
    uint32_t elapsed = seek_dragging ? (uint32_t)lv_slider_get_value(seek_slider) :
                                      player_milliseconds();
    if (duration > 0x7fffffffu) duration = 0x7fffffffu;
    if (duration && elapsed > duration) elapsed = duration;
    if (!seek_dragging) {
        if (lv_slider_get_max_value(seek_slider) != (int32_t)(duration ? duration : 1))
            lv_slider_set_range(seek_slider, 0, duration ? duration : 1);
        lv_slider_set_value(seek_slider, elapsed, LV_ANIM_OFF);
    }
    if (duration) lv_obj_clear_state(seek_slider, LV_STATE_DISABLED);
    else lv_obj_add_state(seek_slider, LV_STATE_DISABLED);
    elapsed /= 1000;
    duration /= 1000;
    lv_snprintf(time, sizeof time, "%02u:%02u", (unsigned)(elapsed / 60), (unsigned)(elapsed % 60));
    if (strcmp(lv_label_get_text(elapsed_label), time)) lv_label_set_text(elapsed_label, time);
    lv_snprintf(time, sizeof time, "%02u:%02u", (unsigned)(duration / 60), (unsigned)(duration % 60));
    if (strcmp(lv_label_get_text(duration_label), time)) lv_label_set_text(duration_label, time);
}

static void create_play_page(lv_obj_t *play, const char *message)
{
    lv_obj_t *stage, *words, *part, *controls, *mode_button, *slider;
    const lv_img_dsc_t *ring_image;
    lv_color_t accent = lv_color_hex(PLAYER_LIGHT_UI ? 0x007f76 : 0x109c91);
    lv_obj_set_style_pad_all(play, 0, 0);
    lv_obj_clear_flag(play, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(play, lv_color_hex(PLAYER_LIGHT_UI ? 0xf6ecde : 0x11191b), 0);
    lv_obj_set_style_bg_opa(play, LV_OPA_COVER, 0);

    stage = plain_panel(play, 40, 7, COVER_SIZE + 4, COVER_SIZE + 4);
    lv_obj_add_flag(stage, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(stage, toggle_cover, LV_EVENT_CLICKED, NULL);
    ring_image = cover_make_record_background();
    if (ring_image) {
        record_ring = lv_img_create(stage);
        lv_obj_clear_flag(record_ring, LV_OBJ_FLAG_CLICKABLE);
        lv_img_set_src(record_ring, ring_image);
    } else {
        record_ring = plain_panel(stage, 0, 0, COVER_SIZE, COVER_SIZE);
        lv_obj_set_style_bg_opa(record_ring, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(record_ring, lv_color_hex(0x14171a), 0);
        lv_obj_set_style_radius(record_ring, LV_RADIUS_CIRCLE, 0);
    }
    lv_obj_center(record_ring);
    cover_image = lv_img_create(stage);
    lv_obj_clear_flag(cover_image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(cover_image);
    record_art = plain_panel(stage, 0, 0, DISC_ART_SIZE, DISC_ART_SIZE);
    lv_obj_center(record_art);
    lv_obj_add_event_cb(record_art, cover_paint_record, LV_EVENT_DRAW_POST, NULL);
    lv_obj_add_flag(record_art, LV_OBJ_FLAG_HIDDEN);
    cover_placeholder = label(stage, LV_SYMBOL_AUDIO, &lv_font_montserrat_28);
    lv_obj_set_style_text_color(cover_placeholder, lv_color_hex(0x7b9491), 0);
    lv_obj_center(cover_placeholder);
    lv_obj_add_flag(cover_image, LV_OBJ_FLAG_HIDDEN);

    title = label(play, "MP3 Player", lyrics_name_font());
    lv_obj_set_width(title, 414);
    lv_obj_set_pos(title, 360, 10);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    artist = label(play, "", lyrics_name_font());
    lv_obj_set_width(artist, 414);
    lv_obj_set_pos(artist, 360, 42);
    lv_obj_set_style_text_align(artist, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_opa(artist, LV_OPA_70, 0);
    lv_label_set_long_mode(artist, LV_LABEL_LONG_DOT);
    part = plain_panel(play, 377, 74, 380, 1);
    lv_obj_set_style_bg_opa(part, LV_OPA_30, 0);
    lv_obj_set_style_bg_color(part, accent, 0);
    words = plain_panel(play, 347, 81, 441, 198);
    lyrics_create(words);
    lv_obj_clear_flag(words, LV_OBJ_FLAG_SCROLLABLE);
    status = label(play, message, LV_FONT_DEFAULT);
    lv_obj_align(status, LV_ALIGN_TOP_RIGHT, -22, 279);

    elapsed_label = label(play, "00:00", LV_FONT_DEFAULT);
    lv_obj_set_pos(elapsed_label, 16, 310);
    duration_label = label(play, "00:00", LV_FONT_DEFAULT);
    lv_obj_align(duration_label, LV_ALIGN_TOP_RIGHT, -16, 310);
    seek_slider = lv_slider_create(play);
    lv_obj_set_size(seek_slider, 657, 8);
    lv_obj_set_pos(seek_slider, 71, 315);
    lv_obj_set_ext_click_area(seek_slider, 12);
    lv_obj_set_style_bg_color(seek_slider, accent, LV_PART_INDICATOR);
    lv_slider_set_range(seek_slider, 0, 1);
    lv_obj_add_event_cb(seek_slider, seek_event, LV_EVENT_ALL, NULL);
    lv_obj_add_state(seek_slider, LV_STATE_DISABLED);

    controls = plain_panel(play, 0, 338, PLAYER_UI_WIDTH, 62);
    part = lv_obj_get_parent(button(controls, LV_SYMBOL_PREV, turn, -1));
    lv_obj_set_size(part, 62, 46);
    lv_obj_align(part, LV_ALIGN_LEFT_MID, 43, 0);
    play_label = button(controls, LV_SYMBOL_PLAY, toggle, 0);
    part = lv_obj_get_parent(play_label);
    lv_obj_set_size(part, 58, 58);
    lv_obj_set_style_radius(part, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(part, accent, 0);
    lv_obj_set_style_text_font(play_label, &lv_font_montserrat_22, 0);
    lv_obj_align(part, LV_ALIGN_LEFT_MID, 131, 0);
    part = lv_obj_get_parent(button(controls, LV_SYMBOL_NEXT, turn, 1));
    lv_obj_set_size(part, 62, 46);
    lv_obj_align(part, LV_ALIGN_LEFT_MID, 216, 0);

    mode_icon = button(controls, LV_SYMBOL_LIST, change_mode, 0);
    mode_button = lv_obj_get_parent(mode_icon);
    lv_obj_set_size(mode_button, 68, 48);
    lv_obj_set_style_bg_color(mode_button, accent, 0);
    lv_obj_align(mode_button, LV_ALIGN_LEFT_MID, 364, 0);
    lv_obj_set_style_text_font(mode_icon, &lv_font_montserrat_22, 0);
    mode_one = label(mode_button, "1", LV_FONT_DEFAULT);
    lv_obj_align(mode_one, LV_ALIGN_BOTTOM_RIGHT, -3, -1);
    lv_obj_add_flag(mode_one, LV_OBJ_FLAG_HIDDEN);

    part = label(controls, LV_SYMBOL_VOLUME_MAX, &lv_font_montserrat_22);
    lv_obj_align(part, LV_ALIGN_LEFT_MID, 505, 0);
    slider = lv_slider_create(controls);
    lv_obj_set_size(slider, 180, 8);
    lv_obj_align(slider, LV_ALIGN_LEFT_MID, 544, 0);
    lv_obj_set_ext_click_area(slider, 12);
    lv_obj_set_style_bg_color(slider, accent, LV_PART_INDICATOR);
    lv_slider_set_range(slider, 0, 63);
    lv_slider_set_value(slider, volume_level, LV_ANIM_OFF);
    lv_obj_add_event_cb(slider, set_volume, LV_EVENT_VALUE_CHANGED, 0);
    volume_label = label(controls, "56%", LV_FONT_DEFAULT);
    lv_obj_align(volume_label, LV_ALIGN_LEFT_MID, 741, 0);
}

static void build_ui(const char *message)
{
    static const char *bands[] = {"80 Hz", "250 Hz", "1 kHz", "3.5 kHz", "9 kHz"};
    lv_obj_t *screen = lv_scr_act();
    lv_obj_t *play, *library, *effects, *row, *visual, *bar;
    unsigned i;
    tabs = lv_tabview_create(screen, LV_DIR_TOP, PLAYER_TAB_HEIGHT);
    lv_obj_set_size(tabs, LV_PCT(100), PLAYER_UI_HEIGHT - PERFORMANCE_BAR_HEIGHT);
    bar = lv_obj_create(screen);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), PERFORMANCE_BAR_HEIGHT);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(bar, lv_color_hex(PLAYER_LIGHT_UI ? 0xe7eef1 : 0x252830), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    performance_label = label(bar, "Measuring performance...", LV_FONT_DEFAULT);
    lv_obj_center(performance_label);
    lv_timer_create(update_performance, 1000, NULL);
    lv_obj_clear_flag(lv_tabview_get_content(tabs), LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(lv_tabview_get_content(tabs), tab_scroll_begin,
                        LV_EVENT_SCROLL_BEGIN, NULL);
    play = lv_tabview_add_tab(tabs, "\xe6\x92\xad\xe6\x94\xbe");
    library = lv_tabview_add_tab(tabs, "\xe6\x9b\xb2\xe5\xba\x93");
    effects = lv_tabview_add_tab(tabs, "\xe5\x9d\x87\xe8\xa1\xa1\xe5\x99\xa8");
    visual = lv_tabview_add_tab(tabs, "\xe9\xa2\x91\xe8\xb0\xb1");
    lv_obj_set_style_text_font(lv_tabview_get_tab_btns(tabs), lyrics_name_font(), LV_PART_ITEMS);
    if (!spectrum_create(visual))
        label(visual, "Spectrum memory unavailable", LV_FONT_DEFAULT);
    create_play_page(play, message);
    create_library(library);

    lv_obj_set_flex_flow(effects, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(effects, 10, 0);
    lv_obj_set_style_pad_row(effects, 4, 0);
    for (i = 0; i < 5; i++) {
        row = lv_obj_create(effects);
        lv_obj_set_size(row, LV_PCT(100), 42);
        lv_obj_set_style_pad_all(row, 2, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_AROUND, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_width(label(row, bands[i], LV_FONT_DEFAULT), 54);
        eq_slider[i] = lv_slider_create(row);
        lv_obj_set_width(eq_slider[i], LV_PCT(55));
        lv_slider_set_mode(eq_slider[i], LV_SLIDER_MODE_SYMMETRICAL);
        lv_slider_set_range(eq_slider[i], -12, 12);
        eq_values[i] = label(row, "0 dB", LV_FONT_DEFAULT);
        lv_obj_set_width(eq_values[i], 50);
        lv_obj_add_event_cb(eq_slider[i], equalize, LV_EVENT_VALUE_CHANGED, (void *)i);
    }
    row = lv_obj_create(effects);
    lv_obj_set_size(row, LV_PCT(100), 54);
    lv_obj_set_style_pad_all(row, 4, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_AROUND, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    button(row, "Reset EQ", reset_eq, 0);
    label(row, "Bass boost", LV_FONT_DEFAULT);
    bass_switch = lv_switch_create(row);
    lv_obj_add_event_cb(bass_switch, bass_changed, LV_EVENT_VALUE_CHANGED, 0);
    bass_slider = lv_slider_create(row);
    lv_obj_set_width(bass_slider, LV_PCT(34));
    lv_slider_set_range(bass_slider, 0, 100);
    lv_slider_set_value(bass_slider, 50, LV_ANIM_OFF);
    lv_obj_add_event_cb(bass_slider, bass_changed, LV_EVENT_VALUE_CHANGED, 0);
    bass_value = label(row, "50%", LV_FONT_DEFAULT);
}

static void track_path(TCHAR *path, unsigned index)
{
    wcscpy(path, music_path);
    wcscat(path, track_name(index));
}

static void cover_task(void *arg)
{
    TCHAR path[272];
    uint32_t job, started;
    (void)arg;
    for (;;) {
        xTaskNotifyWait(0, UINT32_MAX, &job, portMAX_DELAY);
        track_path(path, job & COVER_INDEX_MASK);
        started = DWT->CYCCNT;
        finished_cover_ok = cover_decode(path, player_lock) == 0;
        track_cover_cycles = DWT->CYCCNT - started;
        __DMB();
        finished_cover_job = job;
    }
}

static void ui_task(void *arg);

int main(void)
{

    lv_theme_t *theme;
    StackType_t *audio_stack, *ui_stack, *cover_stack;
    TaskHandle_t audio_handle;
    const char *message;
    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_4);
    SystemCoreClockUpdate();
    delay_init(SystemCoreClock / 1000000UL);
    uart_init(115200);
    bsp_InitExtSDRAM();
    if (!v6_sdram_check()) for (;;) {}
    v6_display_init();
    my_mem_init(SRAMIN);
    my_mem_init(SRAMEX);
    my_mem_init(SRAMCCM);
    v6_touch_init();
    extern volatile uint32_t v6_codec_result;
    v6_codec_result = WM8978_Init();
    WM8978_ADDA_Cfg(1, 0);
    WM8978_Input_Cfg(0, 0, 0);
    WM8978_Output_Cfg(1, 0);
    player_volume(35);
    message = scan_tracks();
    if (sd.fs_type) lyrics_preload_font();
    lv_init();
    lyrics_init_fonts();
    lv_disp_draw_buf_init(&draw, V6_FB0, V6_FB1, PLAYER_UI_WIDTH * PLAYER_UI_HEIGHT);
    lv_disp_drv_init(&display);
    display.hor_res = PLAYER_UI_WIDTH;
    display.ver_res = PLAYER_UI_HEIGHT;
    display.draw_buf = &draw;
    display.flush_cb = v6_display_flush;
    display.wait_cb = v6_display_wait;
    display.direct_mode = 1;
    lv_disp_drv_register(&display);
    lv_indev_drv_init(&input);
    input.type = LV_INDEV_TYPE_POINTER;
    input.read_cb = read_touch;
    lv_indev_drv_register(&input);
    theme = lv_theme_default_init(lv_disp_get_default(), lv_palette_main(LV_PALETTE_TEAL),
                                  lv_palette_main(LV_PALETTE_BLUE), !PLAYER_LIGHT_UI, LV_FONT_DEFAULT);
    lv_disp_set_theme(lv_disp_get_default(), theme);
    spectrum_init();
    build_ui(message);
    if (count) show_track_title(0);
    screen_debug_init();
    audio_stack = mymalloc(SRAMCCM, AUDIO_STACK * sizeof *audio_stack);
    ui_stack = mymalloc(SRAMCCM, UI_STACK * sizeof *ui_stack);
    configASSERT(audio_stack && ui_stack);
    player_lock = xSemaphoreCreateMutexStatic(&player_lock_storage);
    audio_handle = xTaskCreateStatic(audio_task, "audio", AUDIO_STACK, NULL, 3,
                                     audio_stack, &audio_tcb);
    configASSERT(audio_handle && player_lock);
    player_set_task(audio_handle);
    cover_stack = mymalloc(SRAMIN, COVER_STACK * sizeof *cover_stack);
    if (cover_stack)
        cover_handle = xTaskCreateStatic(cover_task, "cover", COVER_STACK, NULL, 1,
                                         cover_stack, &cover_tcb);
    configASSERT(xTaskCreateStatic(ui_task, "display", UI_STACK, (void *)message, 1,
                                   ui_stack, &ui_tcb));
    touch_queue = xQueueCreateStatic(TOUCH_QUEUE_LENGTH, sizeof(TouchSample),
                                     touch_queue_storage, &touch_queue_control);
    configASSERT(touch_queue);
    configASSERT(xTaskCreateStatic(touch_task, "touch", sizeof touch_stack / sizeof touch_stack[0],
                                   NULL, 2, touch_stack, &touch_tcb));
    vTaskStartScheduler();
    configASSERT(0);
}

static void ui_task(void *arg)
{
    const char *message = arg;
    TCHAR path[272];
    char playback_status[48];
    const char *caption, *status_text;
    TickType_t last = xTaskGetTickCount();
    uint32_t refresh = 0, last_scan = 0;
    TickType_t now, ms;
    uint16_t active_tab;
    lv_obj_t *content = lv_tabview_get_content(tabs);
    lv_point_t scroll_end;
    int transitioning;
    for (;;) {
        now = xTaskGetTickCount();
        ms = now - last;
        last = now;
        if (refresh < 250) refresh += ms;
        if (screen_debug_service()) {
            vTaskDelay(1);
            continue;
        }
        if (player_finished) {
            player_finished = 0;
            if (requested < 0 && selected_track) {
                if (play_mode == PLAY_REPEAT_ONE) requested = current;
                else if (play_mode == PLAY_RANDOM) requested = random_track();
                else if (current + 1 < count) requested = current + 1;
            }
        }
        if (requested >= 0) {
            uint32_t started = DWT->CYCCNT;
            seek_request = UINT32_MAX;
            seek_dragging = 0;
            current = requested;
            requested = -1;
            track_path(path, current);
            spectrum_reset();
            xSemaphoreTake(player_lock, portMAX_DELAY);
            player_open(path);
            xSemaphoreGive(player_lock);
            track_start_cycles = DWT->CYCCNT - started;
            selected_track = 1;
            show_track_title(current);
            if (cover_handle && (!cover_job || (cover_job & COVER_INDEX_MASK) != current)) {
                artwork_ready = 0;
                disc_phase_ms = disc_angle = 0;
                set_cover_style();
                cover_job = ((cover_job + (1u << COVER_INDEX_BITS)) & ~COVER_INDEX_MASK) | current;
                xTaskNotify(cover_handle, cover_job, eSetValueWithOverwrite);
            }
            refresh = 250;
        }
        if (cover_job && finished_cover_job == cover_job && displayed_cover_job != cover_job) {
            __DMB();
            artwork_ready = finished_cover_ok;
            displayed_cover_job = cover_job;
            set_cover_style();
        }
        if (seek_request != UINT32_MAX) {
            uint32_t target = seek_request;
            int paused = player_paused;
            seek_request = UINT32_MAX;
            track_path(path, current);
            spectrum_reset();
            xSemaphoreTake(player_lock, portMAX_DELAY);
            player_open_at(path, target, paused);
            xSemaphoreGive(player_lock);
            refresh = 250;
        }
        if (volume_request >= 0) {
            player_volume(volume_request);
            volume_request = -1;
        }
        if ((refresh >= 100 || seek_dragging) && lv_tabview_get_tab_act(tabs) == 0) {
            refresh = 0;
            update_progress();
            caption = player_active && !player_paused ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
            if (strcmp(lv_label_get_text(play_label), caption)) lv_label_set_text(play_label, caption);
            status_text = message;
            if (player_failed) status_text = "Cannot play MP3";
            else if (selected_track) {
                lv_snprintf(playback_status, sizeof playback_status, "%u Hz", player_rate);
                status_text = playback_status;
            } else if (count) status_text = "Select a track";
            else if (!scanning && sd.fs_type) status_text = "No MP3 files found";
            if (strcmp(lv_label_get_text(status), status_text)) lv_label_set_text(status, status_text);
        }
        if (debug_tab_request >= 0) {
            int tab = debug_tab_request;
            debug_tab_request = -1;
            if (tab < PLAYER_TAB_COUNT) lv_tabview_set_act(tabs, (uint32_t)tab, LV_ANIM_OFF);
        }
        active_tab = lv_tabview_get_tab_act(tabs);
        lv_obj_get_scroll_end(content, &scroll_end);
        transitioning = lv_obj_get_scroll_x(content) != scroll_end.x;
        if (!transitioning) spectrum_enable(active_tab == 3);
        if (scanning && now - last_scan >= pdMS_TO_TICKS(35) && !transitioning && !swipe_in_progress) {
            unsigned previous = count;
            scan_track_batch(6);
            last_scan = now;
            if (!previous && count && !selected_track) show_track_title(0);
            if (count != previous || !scanning) update_library();
        }
        if (active_tab == 0 && !transitioning) {
            if (record_mode && artwork_ready && player_active && !player_paused &&
                !swipe_in_progress && lv_tick_elaps(disc_tick) >= DISC_FRAME_MS) {
                uint32_t tick = lv_tick_get();
                disc_phase_ms = (disc_phase_ms + tick - disc_tick) % DISC_REVOLUTION_MS;
                disc_angle = disc_phase_ms * 3600u / DISC_REVOLUTION_MS;
                disc_tick = tick;
                cover_rotate(record_art, disc_angle);
            } else if (!record_mode || !artwork_ready || !player_active || player_paused || swipe_in_progress) {
                disc_tick = lv_tick_get();
            }
            if (selected_track && loaded_lyrics != (int)current) {
                uint32_t started = DWT->CYCCNT;
                track_path(path, current);
                lyrics_load(path, player_lock);
                track_lyrics_cycles = DWT->CYCCNT - started;
                loaded_lyrics = current;
            }
            lyrics_update(seek_dragging ? (uint32_t)lv_slider_get_value(seek_slider) : player_milliseconds());
        } else disc_tick = lv_tick_get();
        lv_timer_handler();
        if (swipe_tab_request >= 0) {
            lv_tabview_set_act(tabs, (uint32_t)swipe_tab_request, LV_ANIM_ON);
            swipe_tab_request = -1;
        }
        if (active_tab == 3 && !transitioning && !swipe_in_progress &&
            lv_tabview_get_tab_act(tabs) == active_tab)
            spectrum_update();
        ui_stack_free = uxTaskGetStackHighWaterMark(NULL);
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}
