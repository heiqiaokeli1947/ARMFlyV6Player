#include "media_ui.h"
#include "ff.h"
#include "malloc.h"
#include "src/extra/libs/sjpg/tjpgd.h"
#include <string.h>
#include <stdint.h>
#include <wchar.h>

#define JPEG_READ_AHEAD 4096
__align(4) static uint8_t jpeg_cache[JPEG_READ_AHEAD];
static lv_img_dsc_t cover;
static uint16_t *disc_pixels;
static uint8_t disc_half_width[DISC_ART_SIZE];
static int show_record, rotation;
static unsigned image_width, image_height;
static uint16_t *pixels;
/* 0 = loaded, 1 = missing, 2 = invalid size, 3 = no memory, 10+ = TJpgDec error. */
volatile unsigned cover_result, cover_width, cover_height;

typedef struct {
    FIL *file;
    SemaphoreHandle_t storage_lock;
    unsigned source_w, source_h, target_w, target_h;
    unsigned next, valid;
} CoverSource;

static size_t jpeg_read(JDEC *decoder, uint8_t *bytes, size_t count)
{
    CoverSource *source = decoder->device;
    FIL *file = source->file;
    UINT received;
    size_t done = 0, take;
    if (!bytes) {
        take = source->valid - source->next;
        if (take >= count) {
            source->next += count;
            return count;
        }
        if (count - take > file->fsize - file->fptr ||
            media_seek(source->storage_lock, file, file->fptr + count - take) != FR_OK) return 0;
        source->next = source->valid = 0;
        return count;
    }
    while (done < count) {
        if (source->next == source->valid) {
            if (media_read(source->storage_lock, file, jpeg_cache, sizeof jpeg_cache, &received) != FR_OK || !received) break;
            source->next = 0;
            source->valid = received;
        }
        take = source->valid - source->next;
        if (take > count - done) take = count - done;
        memcpy(bytes + done, jpeg_cache + source->next, take);
        source->next += take;
        done += take;
    }
    return done;
}

static int jpeg_output(JDEC *decoder, void *bitmap, JRECT *rect)
{
    const uint8_t *src = bitmap;
    const uint8_t *rgb;
    const CoverSource *source = decoder->device;
    unsigned x, y, rx, ry, stride, first_x, first_y, end_x, end_y;
    uint16_t *dst;
    stride = rect->right - rect->left + 1;
    first_x = (rect->left * source->target_w + source->source_w - 1) / source->source_w;
    end_x = ((rect->right + 1) * source->target_w + source->source_w - 1) / source->source_w;
    first_y = (rect->top * source->target_h + source->source_h - 1) / source->source_h;
    end_y = ((rect->bottom + 1) * source->target_h + source->source_h - 1) / source->source_h;
    if (end_x > source->target_w) end_x = source->target_w;
    if (end_y > source->target_h) end_y = source->target_h;
    for (y = first_y; y < end_y; y++) {
        ry = y * source->source_h / source->target_h - rect->top;
        dst = pixels + y * source->target_w + first_x;
        for (x = first_x; x < end_x; x++) {
            rx = x * source->source_w / source->target_w - rect->left;
            rgb = src + 3 * (ry * stride + rx);
            *dst++ = ((rgb[0] & 0xf8) << 8) | ((rgb[1] & 0xfc) << 3) | (rgb[2] >> 3);
        }
    }
    return 1;
}

const lv_img_dsc_t *cover_make_record_background(void)
{
    static lv_img_dsc_t background;
    lv_color_t *pixels;
    const int center = COVER_SIZE / 2;
    unsigned x, y;
    uint16_t page = lv_color_hex(PLAYER_LIGHT_UI ? 0xf6ecde : 0x11191b).full;
    uint16_t base = lv_color_hex(0x14171a).full;
    uint16_t dark = lv_color_hex(0x22272a).full;
    uint16_t bright = lv_color_hex(0x343a3d).full;
    pixels = mymalloc(SRAMEX, COVER_SIZE * COVER_SIZE * sizeof *pixels);
    if (!pixels) return NULL;
    for (y = 0; y < COVER_SIZE; y++) {
        int dy = (int)y - center;
        for (x = 0; x < COVER_SIZE; x++) {
            int dx = (int)x - center;
            int radius_sq = dx * dx + dy * dy;
            uint16_t color = page;
            if (radius_sq < center * center) {
                int groove;
                color = base;
                for (groove = 0; groove < 6; groove++) {
                    int r = center - 4 - 5 * groove;
                    if (radius_sq <= r * r && radius_sq >= (r - 1) * (r - 1)) {
                        color = (groove & 1) ? dark : bright;
                        break;
                    }
                }
            }
            pixels[y * COVER_SIZE + x].full = color;
        }
    }
    background.header.cf = LV_IMG_CF_TRUE_COLOR;
    background.header.w = COVER_SIZE;
    background.header.h = COVER_SIZE;
    background.data_size = COVER_SIZE * COVER_SIZE * sizeof *pixels;
    background.data = (const uint8_t *)pixels;
    return &background;
}

static void make_disc(void)
{
    unsigned size = image_width < image_height ? image_width : image_height;
    unsigned left = (image_width - size) / 2, top = (image_height - size) / 2;
    unsigned x, y, sy;
    const int center = DISC_ART_SIZE / 2;
    const int radius = center - 1;
    if (!disc_pixels) return;
    for (y = 0; y < DISC_ART_SIZE; y++) {
        int dy = (int)y - center;
        int width = radius;
        while (width && width * width + dy * dy > radius * radius) width--;
        disc_half_width[y] = width;
        sy = top + y * size / DISC_ART_SIZE;
        for (x = 0; x < DISC_ART_SIZE; x++)
            disc_pixels[y * DISC_ART_SIZE + x] = pixels[sy * image_width + left + x * size / DISC_ART_SIZE];
    }
}

/* Interpolate the existing degree table for 0.1 degree animation steps. */
static int32_t disc_sine(unsigned angle)
{
    unsigned degree = angle / 10u;
    int32_t a = lv_trigo_sin(degree);
    int32_t b = lv_trigo_sin(degree + 1);
    return a + (b - a) * (int)(angle % 10u) / 10;
}

void cover_paint_record(lv_event_t *event)
{
    lv_draw_ctx_t *ctx;
    lv_area_t box, clip;
    lv_color_t *row;
    int x, y, left, right, dx, dy, width, stride;
    int32_t sine, cosine, sx, sy;
    const int center = DISC_ART_SIZE / 2;
    if (!show_record || !disc_pixels) return;
    ctx = lv_event_get_draw_ctx(event);
    if (!ctx || !ctx->buf) return;
    lv_obj_get_coords(lv_event_get_target(event), &box);
    if (!_lv_area_intersect(&clip, &box, ctx->clip_area)) return;
    if (ctx->wait_for_finish) ctx->wait_for_finish(ctx);
    sine = disc_sine(rotation);
    cosine = disc_sine(rotation + 900);
    stride = lv_area_get_width(ctx->buf_area);
    for (y = clip.y1; y <= clip.y2; y++) {
        dy = y - box.y1 - center;
        width = disc_half_width[y - box.y1];
        if (!width) continue;
        left = LV_MAX(clip.x1, box.x1 + center - width);
        right = LV_MIN(clip.x2, box.x1 + center + width);
        dx = left - box.x1 - center;
        sx = (center << 15) + (1 << 14) + cosine * dx + sine * dy;
        sy = (center << 15) + (1 << 14) - sine * dx + cosine * dy;
        row = (lv_color_t *)ctx->buf + (y - ctx->buf_area->y1) * stride + left - ctx->buf_area->x1;
        for (x = left; x <= right; x++) {
            row++->full = disc_pixels[(sy >> 15) * DISC_ART_SIZE + (sx >> 15)];
            sx += cosine;
            sy -= sine;
        }
    }
}

void cover_rotate(lv_obj_t *image, unsigned angle)
{
    if (show_record && (int)angle != rotation) {
        rotation = angle;
        lv_obj_invalidate(image);
    }
}

unsigned cover_decode(const TCHAR *track, SemaphoreHandle_t storage_lock)
{
    TCHAR name[272];
    TCHAR *suffix;
    FIL file;
    JDEC decoder;
    void *work;
    CoverSource source;
    JRESULT result;
    unsigned shift = 0, longest;
    cover_result = 1;
    cover_width = cover_height = 0;
    if (wcslen(track) >= 270) return cover_result;
    wcscpy(name, track);
    suffix = wcsrchr(name, L'.');
    if (!suffix) return cover_result;
    wcscpy(suffix, L".jpg");
    if (media_open(storage_lock, &file, name) != FR_OK) {
        wcscpy(suffix, L".jpeg");
        if (media_open(storage_lock, &file, name) != FR_OK) return cover_result;
    }
    if (!pixels) pixels = mymalloc(SRAMEX, COVER_SIZE * COVER_SIZE * 2);
    if (!disc_pixels) disc_pixels = mymalloc(SRAMEX, DISC_ART_SIZE * DISC_ART_SIZE * sizeof *disc_pixels);
    work = mymalloc(SRAMEX, 8192);
    source.file = &file;
    source.storage_lock = storage_lock;
    source.next = source.valid = 0;
    if (!pixels || !work) {
        cover_result = 3;
    } else {
        result = jd_prepare(&decoder, jpeg_read, work, 8192, &source);
        if (result != JDR_OK) cover_result = 10 + result;
        else {
            cover_width = decoder.width;
            cover_height = decoder.height;
            if (!decoder.width || !decoder.height || decoder.width > 4096 || decoder.height > 4096) {
                cover_result = 2;
            } else {
                longest = decoder.width > decoder.height ? decoder.width : decoder.height;
                while (shift < 3 && (longest >> shift) > COVER_SIZE * 2 &&
                       (decoder.width >> (shift + 1)) && (decoder.height >> (shift + 1))) shift++;
                source.source_w = decoder.width >> shift;
                source.source_h = decoder.height >> shift;
                longest = decoder.width > decoder.height ? decoder.width : decoder.height;
                if (longest < COVER_SIZE) longest = COVER_SIZE;
                image_width = source.target_w = (decoder.width * COVER_SIZE + longest - 1) / longest;
                image_height = source.target_h = (decoder.height * COVER_SIZE + longest - 1) / longest;
                result = jd_decomp(&decoder, jpeg_output, shift);
                cover_result = result == JDR_OK ? 0 : 10 + result;
            }
        }
    }
    if (work) myfree(SRAMEX, work);
    media_close(storage_lock, &file);
    if (!cover_result) make_disc();
    return cover_result;
}

void cover_show(lv_obj_t *image, lv_obj_t *art, lv_obj_t *placeholder, int loaded, int record)
{
    show_record = loaded && record && disc_pixels;
    lv_obj_add_flag(image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(art, LV_OBJ_FLAG_HIDDEN);
    if (!loaded || (record && !show_record)) {
        lv_obj_clear_flag(placeholder, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (show_record) {
        lv_obj_clear_flag(art, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(art);
    } else {
        cover.header.cf = LV_IMG_CF_TRUE_COLOR;
        cover.header.w = image_width;
        cover.header.h = image_height;
        cover.data_size = image_width * image_height * 2;
        cover.data = (const uint8_t *)pixels;
        lv_img_cache_invalidate_src(&cover);
        lv_img_set_src(image, &cover);
        lv_obj_set_size(image, image_width, image_height);
        lv_obj_center(image);
        lv_obj_clear_flag(image, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(image);
    }
    lv_obj_add_flag(placeholder, LV_OBJ_FLAG_HIDDEN);
}
