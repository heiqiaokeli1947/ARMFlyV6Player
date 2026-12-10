#include "lyrics.h"
#include "ff.h"
#include "malloc.h"
#include "sys.h"
#include "v6_board.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MAX_CUES 512
#define TEXT_BYTES 32768
#define MAX_GLYPHS 768
#define MAX_NAME_GLYPHS 256
#define GLYPH_BYTES 72
#define LINE_BYTES 512
#define FONT_PATH L"0:/LYRICS.FNT"
/* Reserve the tail of the V6's 16 MiB SDRAM, above both frame buffers and heaps. */
#define FONT_SDRAM ((uint8_t *)V6_FONT_BASE)
#define FONT_SDRAM_BYTES (V6_LIBRARY_BASE - V6_FONT_BASE)
#define FONT_READ_CHUNK (48U * 1024U)
#define FONT_READ_FALLBACK (16U * 1024U)

typedef struct { uint32_t time; uint16_t text; } Cue;
typedef struct { uint32_t code; uint8_t bits[GLYPH_BYTES]; } Glyph;
typedef struct { Glyph *items; unsigned count, capacity; } GlyphCache;
typedef struct {
    FIL file;
    SemaphoreHandle_t lock;
    uint32_t unicode_slots;
    int open, extended, failed;
} FontReader;

volatile uint32_t lyrics_font_sdram_bytes, lyrics_font_preload_cycles;
volatile uint32_t lyrics_font_read_cycles, lyrics_font_copy_cycles, lyrics_font_read_calls;
static uint32_t memory_font_slots;
static int memory_font_extended;
static Cue *cues;
static char *text;
static GlyphCache words, names;
static unsigned cue_count, text_used;
static int shown = -2;
static int font_warning, truncated;
#define LYRICS_LINES 5
static lv_obj_t *lines[LYRICS_LINES], *notice;
static lv_font_t font, name_font;

static int glyph_index(const GlyphCache *cache, uint32_t code)
{
    unsigned lo = 0, hi = cache->count, mid;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (cache->items[mid].code < code) lo = mid + 1;
        else hi = mid;
    }
    return lo < cache->count && cache->items[lo].code == code ? (int)lo : -1;
}

static uint32_t font_record(uint32_t code, uint32_t unicode_slots, int extended)
{
    uint16_t oem;
    unsigned hi, lo;
    if (unicode_slots) return code < unicode_slots ? 12 + 4 * code : 0;
    oem = code <= 0xffff ? ff_convert((WCHAR)code, 0) : 0;
    hi = oem >> 8;
    lo = oem & 255;
    if (extended && hi >= 0x81 && hi <= 0xfe && lo >= 0x40 && lo <= 0xfe && lo != 0x7f)
        return 8 + ((hi - 0x81) * 190 + lo - 0x40 - (lo > 0x7f)) * GLYPH_BYTES;
    if (!extended && hi >= 0xa1 && hi <= 0xf7 && lo >= 0xa1 && lo <= 0xfe)
        return 8 + ((hi - 0xa1) * 94 + lo - 0xa1) * GLYPH_BYTES;
    return 0;
}

static const uint8_t *memory_glyph(uint32_t code)
{
    uint32_t size = lyrics_font_sdram_bytes;
    uint32_t record = font_record(code, memory_font_slots, memory_font_extended);
    if (!record) return NULL;
    if (memory_font_slots) {
        memcpy(&record, FONT_SDRAM + record, sizeof record);
        if (record < 12 + 4 * memory_font_slots) return NULL;
    }
    return record <= size && size - record >= GLYPH_BYTES ? FONT_SDRAM + record : NULL;
}

void lyrics_preload_font(void)
{
    FIL file;
    uint8_t *buffer;
    UINT read, chunk, capacity = FONT_READ_CHUNK;
    uint32_t phase;
    FRESULT result;
    uint32_t offset = 0, bytes, slots = 0, start = DWT->CYCCNT;
    int extended = 0;
    if (lyrics_font_sdram_bytes || f_open(&file, FONT_PATH, FA_READ) != FR_OK) return;
    bytes = f_size(&file);
    if (bytes >= 8 && bytes <= FONT_SDRAM_BYTES) {
        buffer = mymalloc(SRAMIN, capacity);
        if (!buffer) {
            capacity = FONT_READ_FALLBACK;
            buffer = mymalloc(SRAMIN, capacity);
        }
        if (buffer) {
            while (offset < bytes) {
                chunk = bytes - offset > capacity ? capacity : bytes - offset;
                phase = DWT->CYCCNT;
                result = f_read_contiguous(&file, buffer, chunk, &read);
                lyrics_font_read_cycles += DWT->CYCCNT - phase;
                lyrics_font_read_calls++;
                if (result != FR_OK || read != chunk) break;
                if (!offset) {
                    if (read >= 12 && !memcmp(buffer, "LRC24U01", 8)) {
                        memcpy(&slots, buffer + 8, sizeof slots);
                        if (!slots || slots > 0x110000UL || 12 + 4 * slots > bytes) break;
                    } else if (!memcmp(buffer, "LRC24GB1", 8) || !memcmp(buffer, "LRC24GB2", 8)) {
                        extended = buffer[7] == '2';
                    } else break;
                }
                phase = DWT->CYCCNT;
                memcpy(FONT_SDRAM + offset, buffer, chunk);
                lyrics_font_copy_cycles += DWT->CYCCNT - phase;
                offset += chunk;
            }
            myfree(SRAMIN, buffer);
        }
    }
    f_close(&file);
    if (offset && offset == bytes) {
        memory_font_slots = slots;
        memory_font_extended = extended;
        lyrics_font_sdram_bytes = bytes;
    }
    lyrics_font_preload_cycles = DWT->CYCCNT - start;
}

static bool glyph_dsc(const lv_font_t *f, lv_font_glyph_dsc_t *dsc,
                      uint32_t code, uint32_t next)
{
    const GlyphCache *cache = f == &name_font ? &names : &words;
    (void)next;
    if (code < 128 || (lyrics_font_sdram_bytes ? !memory_glyph(code) : glyph_index(cache, code) < 0)) return false;
    dsc->adv_w = 24;
    dsc->box_w = 24;
    dsc->box_h = 24;
    dsc->ofs_x = 0;
    dsc->ofs_y = -3;
    dsc->bpp = 1;
    dsc->is_placeholder = 0;
    return true;
}

static const uint8_t *glyph_bitmap(const lv_font_t *f, uint32_t code)
{
    const GlyphCache *cache = f == &name_font ? &names : &words;
    int index;
    if (lyrics_font_sdram_bytes) return memory_glyph(code);
    index = glyph_index(cache, code);
    return index < 0 ? 0 : cache->items[index].bits;
}

static int compare_cue(const void *left, const void *right)
{
    const Cue *a = left, *b = right;
    return a->time < b->time ? -1 : a->time > b->time ? 1 :
           (int)a->text - (int)b->text;
}

static int compare_glyph(const void *left, const void *right)
{
    const Glyph *a = left, *b = right;
    return (int)a->code - (int)b->code;
}

static int digit(char c)
{
    return c >= '0' && c <= '9';
}

static const char *timestamp(const char *p, uint32_t *time)
{
    unsigned min = 0, sec = 0, ms = 0, digits = 0, scale = 100;
    if (*p++ != '[' || !digit(*p)) return 0;
    while (digit(*p)) {
        if (++digits > 3) return 0;
        min = min * 10 + (*p++ - '0');
    }
    if (*p++ != ':' || !digit(*p)) return 0;
    digits = 0;
    while (digit(*p)) {
        if (++digits > 2) return 0;
        sec = sec * 10 + (*p++ - '0');
    }
    if (sec >= 60) return 0;
    if (*p == '.' || *p == ':') {
        p++;
        if (!digit(*p)) return 0;
        while (digit(*p)) {
            if (!scale) return 0;
            ms += (*p++ - '0') * scale;
            scale /= 10;
        }
    }
    if (*p != ']') return 0;
    *time = (min * 60 + sec) * 1000 + ms;
    return p + 1;
}

static int parse_line(char *line, long *offset)
{
    const char *p = line, *next, *body;
    char *end;
    long value;
    unsigned length, tags = 0;
    uint32_t time;
    if (!strncmp(p, "[offset:", 8)) {
        value = strtol(p + 8, &end, 10);
        if (end != p + 8 && *end == ']' && value >= -600000 && value <= 600000)
            *offset = value;
        return 1;
    }
    body = p;
    while ((next = timestamp(body, &time)) != 0) {
        body = next;
        tags++;
    }
    if (body == p) return 1;
    length = strlen(body) + 1;
    if (length > TEXT_BYTES - text_used || tags > MAX_CUES - cue_count) return 0;
    memcpy(text + text_used, body, length);
    while (p < body) {
        p = timestamp(p, &time);
        cues[cue_count].time = time;
        cues[cue_count++].text = text_used;
    }
    text_used += length;
    return 1;
}

static uint32_t utf8_next(const unsigned char **ptr)
{
    const unsigned char *p = *ptr;
    uint32_t code = *p++;
    unsigned n;
    if (code < 128) {
        *ptr = p;
        return code;
    }
    if (code >= 0xc2 && code <= 0xdf) { n = 1; code &= 0x1f; }
    else if (code >= 0xe0 && code <= 0xef) { n = 2; code &= 0xf; }
    else if (code >= 0xf0 && code <= 0xf4) { n = 3; code &= 7; }
    else { *ptr = p; return 0xfffd; }
    while (n--) {
        if ((*p & 0xc0) != 0x80) { *ptr = p; return 0xfffd; }
        code = (code << 6) | (*p++ & 0x3f);
    }
    *ptr = p;
    return code;
}

static int open_font(FontReader *reader)
{
    char magic[8];
    UINT read;
    if (reader->open) return 1;
    if (reader->failed) return 0;
    if (media_open(reader->lock, &reader->file, FONT_PATH) == FR_OK) {
        if (media_read(reader->lock, &reader->file, magic, sizeof magic, &read) == FR_OK &&
            read == sizeof magic) {
            if (!memcmp(magic, "LRC24U01", 8) &&
                media_read(reader->lock, &reader->file, &reader->unicode_slots, 4, &read) == FR_OK &&
                read == 4 && reader->unicode_slots && reader->unicode_slots <= 0x110000UL &&
                12 + 4 * reader->unicode_slots <= reader->file.fsize) {
                reader->open = 1;
                return 1;
            }
            if (!memcmp(magic, "LRC24GB1", 8) || !memcmp(magic, "LRC24GB2", 8)) {
                reader->open = 1;
                reader->extended = magic[7] == '2';
                return 1;
            }
        }
        media_close(reader->lock, &reader->file);
    }
    reader->failed = 1;
    return 0;
}

static int cache_text(FontReader *reader, GlyphCache *cache, const char *value)
{
    unsigned j;
    uint32_t code, record;
    UINT read;
    int ok = 1;
    const unsigned char *p = (const unsigned char *)value;
    while (*p) {
        code = utf8_next(&p);
        if (code < 128) continue;
        for (j = 0; j < cache->count && cache->items[j].code != code; j++) {}
        if (j < cache->count) continue;
        if (!cache->items || cache->count == cache->capacity || !open_font(reader)) return 0;
        record = font_record(code, reader->unicode_slots, reader->extended);
        if (!record || (reader->unicode_slots &&
            (media_seek(reader->lock, &reader->file, record) != FR_OK ||
             media_read(reader->lock, &reader->file, &record, 4, &read) != FR_OK || read != 4 ||
             record < 12 + 4 * reader->unicode_slots))) {
            ok = 0;
            continue;
        }
        if (record > reader->file.fsize || reader->file.fsize - record < GLYPH_BYTES ||
            media_seek(reader->lock, &reader->file, record) != FR_OK ||
            media_read(reader->lock, &reader->file, cache->items[j].bits, GLYPH_BYTES, &read) != FR_OK ||
            read != GLYPH_BYTES) {
            ok = 0;
            continue;
        }
        cache->items[j].code = code;
        cache->count++;
    }
    return ok;
}

static void finish_font(FontReader *reader, GlyphCache *cache)
{
    if (reader->open) media_close(reader->lock, &reader->file);
    if (cache->count > 1) qsort(cache->items, cache->count, sizeof *cache->items, compare_glyph);
}

static void cache_font(SemaphoreHandle_t lock)
{
    FontReader reader;
    unsigned i;
    memset(&reader, 0, sizeof reader);
    reader.lock = lock;
    for (i = 0; i < text_used; i += strlen(text + i) + 1) {
        if (!cache_text(&reader, &words, text + i)) font_warning = 1;
        if (reader.failed) break;
    }
    finish_font(&reader, &words);
}

const lv_font_t *lyrics_name_font(void)
{
    return &name_font;
}

void lyrics_cache_track_name(const char *name)
{
    FontReader reader;
    memset(&reader, 0, sizeof reader);
    if (lyrics_font_sdram_bytes) return;
    cache_text(&reader, &names, name);
    finish_font(&reader, &names);
}

void lyrics_load(const TCHAR *track, SemaphoreHandle_t storage_lock)
{
    FIL file;
    UINT read;
    unsigned char block[512];
    TCHAR path[272], *ext;
    char line[LINE_BYTES];
    unsigned i, count = 0;
    long offset = 0, t;
    int spill = 0, first = 1, done = 0;
    cue_count = text_used = words.count = font_warning = truncated = 0;
    shown = -2;
    if (!cues || !text || wcslen(track) >= 272) return;
    wcscpy(path, track);
    ext = wcsrchr(path, L'.');
    if (!ext) return;
    wcscpy(ext, L".lrc");
    if (media_open(storage_lock, &file, path) != FR_OK) return;
    while (!done && media_read(storage_lock, &file, block, sizeof block, &read) == FR_OK && read) {
        i = 0;
        if (first && read >= 3 && !memcmp(block, "\xef\xbb\xbf", 3)) i = 3;
        first = 0;
        for (; i < read; i++) {
            if (block[i] == '\r') continue;
            if (block[i] == '\n') {
                line[count] = 0;
                if (spill) truncated = 1;
                else if (!parse_line(line, &offset)) { truncated = done = 1; break; }
                spill = 0;
                count = 0;
            } else if (count + 1 < sizeof line) line[count++] = block[i];
            else spill = 1;
        }
    }
    if (!done && count && !spill) {
        line[count] = 0;
        if (!parse_line(line, &offset)) truncated = 1;
    } else if (spill) truncated = 1;
    media_close(storage_lock, &file);
    for (i = 0; i < cue_count; i++) {
        t = (long)cues[i].time + offset;
        cues[i].time = t < 0 ? 0 : (uint32_t)t;
    }
    qsort(cues, cue_count, sizeof *cues, compare_cue);
    if (lyrics_font_sdram_bytes) {
        const unsigned char *p = (const unsigned char *)text;
        const unsigned char *end = p + text_used;
        while (p < end) {
            uint32_t code = utf8_next(&p);
            if (code >= 128 && !memory_glyph(code)) {
                font_warning = 1;
                break;
            }
        }
    } else cache_font(storage_lock);
}

void lyrics_init_fonts(void)
{
    font.get_glyph_dsc = glyph_dsc;
    font.get_glyph_bitmap = glyph_bitmap;
    font.line_height = 31;
    font.base_line = 5;
    font.fallback = &lv_font_montserrat_22;
    name_font = font;
}

void lyrics_create(lv_obj_t *parent)
{
    unsigned i;
    cues = mymalloc(SRAMEX, MAX_CUES * sizeof *cues);
    text = mymalloc(SRAMEX, TEXT_BYTES);
    if (!lyrics_font_sdram_bytes) {
        words.capacity = MAX_GLYPHS;
        words.items = mymalloc(SRAMEX, MAX_GLYPHS * sizeof *words.items);
        names.capacity = MAX_NAME_GLYPHS;
        names.items = mymalloc(SRAMEX, MAX_NAME_GLYPHS * sizeof *names.items);
    }
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(parent, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(parent, 0, 0);
    lv_obj_set_style_pad_row(parent, 2, 0);
    for (i = 0; i < LYRICS_LINES; i++) {
        lines[i] = lv_label_create(parent);
        lv_obj_set_width(lines[i], LV_PCT(96));
        lv_obj_set_style_text_align(lines[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(lines[i], &font, 0);
        lv_obj_set_height(lines[i], 33);
        lv_label_set_long_mode(lines[i], LV_LABEL_LONG_DOT);
        if (i == LYRICS_LINES / 2) {
            lv_obj_set_style_text_color(lines[i], lv_color_hex(PLAYER_LIGHT_UI ? 0x006b65 : 0xa2efe3), 0);
            lv_obj_set_style_bg_color(lines[i], lv_color_hex(PLAYER_LIGHT_UI ? 0xdbeee5 : 0x173b38), 0);
            lv_obj_set_style_bg_opa(lines[i], LV_OPA_COVER, 0);
            lv_obj_set_style_radius(lines[i], 6, 0);
        } else lv_obj_set_style_text_opa(lines[i], LV_OPA_70, 0);
        lv_label_set_text_static(lines[i], "");
    }
    notice = lv_label_create(parent);
    lv_label_set_text_static(notice, "");
}

void lyrics_update(uint32_t milliseconds)
{
    unsigned lo = 0, hi = cue_count, mid, i;
    int active, slot;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (cues[mid].time <= milliseconds) lo = mid + 1;
        else hi = mid;
    }
    active = (int)lo - 1;
    if (active == shown) return;
    shown = active;
    for (i = 0; i < LYRICS_LINES; i++) {
        slot = active + (int)i - LYRICS_LINES / 2;
        lv_label_set_text(lines[i], slot >= 0 && (unsigned)slot < cue_count ?
                          text + cues[slot].text : "");
    }
    lv_label_set_text_static(notice, !cues || !text ? "Lyrics memory unavailable" :
        !cue_count ? "No timed lyrics" :
        font_warning ? "Some glyphs unavailable - check LYRICS.FNT" :
        truncated ? "Lyrics limited by file size" : "");
}
