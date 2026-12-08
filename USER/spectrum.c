#include "media_ui.h"
#include "v6_board.h"
#include "malloc.h"
#include "player.h"
#include "FreeRTOS.h"
#include "task.h"
#include "perf.h"
#include <math.h>
#include <string.h>

#define FFT_N 4096
#define FFT_HALF (FFT_N / 2)
#define BANDS 600
#define HISTORY 180
#define GRAPH_W SPECTRUM_WIDTH
#define GRAPH_H 346
#define GRAPH_TOP 6
#define TIME_STEP_X 1
#define TIME_ROWS_PER_PIXEL 2
#define TIME_RISE ((HISTORY - 1 + TIME_ROWS_PER_PIXEL - 1) / TIME_ROWS_PER_PIXEL)
#define TIME_SWEEP ((HISTORY - 1) * TIME_STEP_X)
#define GRAPH_EDGE ((GRAPH_W - BANDS - TIME_SWEEP) / 2)
#define FRONT_BASE (GRAPH_H - 4)
#define MAX_ELEVATION 250
#define DISPLAY_FLOOR_DB (-80)
#define DISPLAY_CEILING_DB (-10)
#if HISTORY > UINT8_MAX || GRAPH_EDGE < 1 || FRONT_BASE < TIME_RISE + MAX_ELEVATION || MAX_ELEVATION > UINT8_MAX
#error Spectrum history does not fit the plot or its pixel owner index
#endif
#define AXIS_TICKS 5
#define COLOR_KEY_WIDTH 144
#define COLOR_KEY_HEIGHT 9
#define STREAM_ROWS 3
#define UPDATE_INTERVAL_MS 33
#define PI 3.14159265358979323846f

typedef struct { float r, i; } Complex;
static short *ring;
static Complex *fft;
static float *window, *powers;
static uint16_t low_band[BANDS], high_band[BANDS];
static float power_level[256];
static Complex stage_rotation[12], real_rotation;
static unsigned band_rate;
static unsigned frequency_span = 20000;
static uint8_t *history;
/* Separate planes let DMA2D convert the level indices directly. */
static uint8_t *graph, *owners;
static uint32_t clut[256];
volatile uint32_t v6_plot_dma2d_operations, v6_plot_dma2d_errors;
static uint8_t peaks[HISTORY];
static uint32_t history_tick[HISTORY], history_label_tick;
static lv_obj_t *history_label;
static uint16_t ink_left[HISTORY], ink_right[HISTORY];
static int origin_x, origin_y, time_phase;
static int visible_top = FRONT_BASE, visible_left = GRAPH_W, visible_right = -1;
static uint16_t axis_color;
volatile uint32_t spectrum_render_cycles, spectrum_write_cycles, spectrum_write_pixels;
static unsigned pos, available, rate, head, frames;
static volatile int enabled;
static uint32_t updated;
static lv_obj_t *view, *tick_label[AXIS_TICKS], *tick_mark[AXIS_TICKS];
static uint16_t palette[256], base_palette[256];
static lv_obj_t *color_slider, *color_floor_label, *color_ceiling_label;
static int color_floor = DISPLAY_FLOOR_DB, color_ceiling = DISPLAY_CEILING_DB;
static uint8_t elevation[256], level_at_height[MAX_ELEVATION + 1];
static lv_color_t color_key[COLOR_KEY_WIDTH * COLOR_KEY_HEIGHT];
static lv_img_dsc_t color_key_image;
static void clear_plot(void)
{
    origin_x = origin_y = time_phase = 0;
    visible_top = FRONT_BASE;
    if (graph && owners) {
        memset(graph, 0, GRAPH_W * GRAPH_H);
        memset(owners, 0, GRAPH_W * GRAPH_H);
    }
    if (view) lv_obj_invalidate(view);
}
static uint16_t level_color(unsigned level)
{
    /* Give mid-level energy more of the warm part of the color scale. */
    static const uint8_t positions[] = {0, 16, 42, 70, 94, 120, 154, 203, 255};
#if PLAYER_LIGHT_UI
    static const uint8_t stops[][3] = {
        {34, 51, 115}, {40, 84, 177}, {22, 145, 180}, {16, 149, 104},
        {117, 155, 31}, {225, 172, 29}, {216, 99, 24}, {197, 49, 39}, {113, 12, 37}
    };
#else
    static const uint8_t stops[][3] = {
        {43, 47, 131}, {61, 100, 242}, {34, 197, 245}, {37, 221, 152},
        {158, 239, 59}, {250, 219, 48}, {255, 131, 36}, {244, 59, 43}, {155, 12, 42}
    };
#endif
    unsigned index = 0, width, mix;
    const uint8_t *a, *b;
    while (level > positions[index + 1]) index++;
    width = positions[index + 1] - positions[index];
    mix = level - positions[index];
    a = stops[index];
    b = stops[index + 1];
    return lv_color_make((a[0] * (width - mix) + b[0] * mix) / width,
                         (a[1] * (width - mix) + b[1] * mix) / width,
                         (a[2] * (width - mix) + b[2] * mix) / width).full;
}

static void update_color_palette(void)
{
    const int steps = DISPLAY_CEILING_DB - DISPLAY_FLOOR_DB;
    const int lower = (color_floor - DISPLAY_FLOOR_DB) * 254;
    const int span = (color_ceiling - color_floor) * 254;
    unsigned i;
    for (i = 1; i < 256; i++) {
        int offset = ((int)i - 1) * steps - lower;
        unsigned color = offset <= 0 ? 1 : offset >= span ? 255 :
                         1 + (offset * 254 + span / 2) / span;
        palette[i] = base_palette[color];
    }
    for (i = 0; i < 256; i++)
        clut[i] = 0xff000000u | ((uint32_t)(palette[i] & 0xf800u) << 8) |
                  ((uint32_t)(palette[i] & 0x07e0u) << 5) |
                  ((uint32_t)(palette[i] & 0x001fu) << 3);
}

void spectrum_init(void)
{
    unsigned i, step, level, x, y;
    float angle;
    ring = mymalloc(SRAMEX, FFT_N * sizeof *ring);
    fft = mymalloc(SRAMCCM, FFT_HALF * sizeof *fft);
    window = mymalloc(SRAMCCM, FFT_N * sizeof *window);
    powers = mymalloc(SRAMCCM, (FFT_HALF + 1) * sizeof *powers);
    history = mymalloc(SRAMEX, HISTORY * BANDS);
    graph = mymalloc(SRAMEX, GRAPH_W * GRAPH_H);
    owners = mymalloc(SRAMEX, GRAPH_W * GRAPH_H);
    if (!ring || !fft || !window || !powers || !history || !graph || !owners) return;
    clear_plot();
    for (i = 0; i < FFT_N; i++) window[i] = (0.5f - 0.5f * cosf(2 * PI * i / (FFT_N - 1))) / 32768.0f;
    for (step = 2, i = 0; step <= FFT_HALF; step <<= 1, i++) {
        angle = -2 * PI / step;
        stage_rotation[i].r = cosf(angle);
        stage_rotation[i].i = sinf(angle);
    }
    real_rotation.r = cosf(-2 * PI / FFT_N);
    real_rotation.i = sinf(-2 * PI / FFT_N);
    for (i = 0; i < 256; i++) {
        float fraction = i ? (i - 1) / 254.0f : 0.0f;
        float db = DISPLAY_FLOOR_DB + (DISPLAY_CEILING_DB - DISPLAY_FLOOR_DB) * fraction;
        power_level[i] = 1048576.0f * powf(10.0f, db / 10.0f);
        base_palette[i] = level_color(i);
        /* A fixed curve lifts quieter traces without changing historical frames. */
        elevation[i] = i ? (uint8_t)(1.5f + (MAX_ELEVATION - 1) * sqrtf(fraction)) : 0;
    }
    /* Use an inverse lookup to shade the connectors without per-pixel division. */
    for (i = 0, level = 1; i <= MAX_ELEVATION; i++) {
        while (level < 255 && elevation[level + 1] <= i) level++;
        level_at_height[i] = level;
    }
    for (x = 0; x < COLOR_KEY_WIDTH; x++) {
        uint16_t color = base_palette[1 + (x * 254u + (COLOR_KEY_WIDTH - 1) / 2) / (COLOR_KEY_WIDTH - 1)];
        for (y = 0; y < COLOR_KEY_HEIGHT; y++) color_key[y * COLOR_KEY_WIDTH + x].full = color;
    }
    color_key_image.header.cf = LV_IMG_CF_TRUE_COLOR;
    color_key_image.header.w = COLOR_KEY_WIDTH;
    color_key_image.header.h = COLOR_KEY_HEIGHT;
    color_key_image.data_size = sizeof color_key;
    color_key_image.data = (const uint8_t *)color_key;
    palette[0] = PLAYER_LIGHT_UI ? 0xf79e : 0x0862;
    axis_color = PLAYER_LIGHT_UI ? 0x8c92 : 0x39e8;
    update_color_palette();
}

void spectrum_reset(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
        vTaskSuspendAll();
        pos = available = 0;
        xTaskResumeAll();
    } else {
        pos = available = 0;
    }
    frames = head = band_rate = 0;
    history_label_tick = lv_tick_get();
    if (history_label) lv_label_set_text(history_label, "History 0.0 s   |   Older: up-right");
    clear_plot();
}

void spectrum_enable(int enable)
{
    if (enabled == enable) return;
    enabled = enable;
    spectrum_reset();
}

void spectrum_feed(const short *pcm, unsigned count, unsigned sample_rate)
{
    unsigned i;
    if (!enabled || !ring) return;
    if (rate != sample_rate) {
        rate = sample_rate;
        pos = available = 0;
    }
    for (i = 0; i + 1 < count; i += 2) {
        ring[pos] = ((int)pcm[i] + pcm[i + 1]) / 2;
        pos = (pos + 1) & (FFT_N - 1);
        if (available < FFT_N) available++;
    }
}

/* Pack even/odd samples as a half-length complex FFT, then recover real bins. */
static unsigned snapshot(void)
{
    unsigned i, j, bit, x, sample_rate = 0;
    vTaskSuspendAll();
    if (available == FFT_N) {
        sample_rate = rate;
        for (i = 0, j = 0; i < FFT_HALF; i++) {
            x = (pos + 2 * i) & (FFT_N - 1);
            fft[j].r = ring[x] * window[2 * i];
            fft[j].i = ring[(x + 1) & (FFT_N - 1)] * window[2 * i + 1];
            for (bit = FFT_HALF >> 1; bit && (j & bit); bit >>= 1) j ^= bit;
            j ^= bit;
        }
    }
    xTaskResumeAll();
    return sample_rate;
}

static void transform(void)
{
    unsigned i, j, step, k, stage;
    float wr, wi, tr, ti, r, im, er, ei, or, oi;
    Complex a, b, rot;
    for (step = 2, stage = 0; step <= FFT_HALF; step <<= 1, stage++) {
        rot = stage_rotation[stage];
        wr = 1;
        wi = 0;
        for (j = 0; j < step / 2; j++) {
            for (i = j; i < FFT_HALF; i += step) {
                k = i + step / 2;
                a = fft[i];
                b = fft[k];
                tr = wr*b.r - wi*b.i;
                ti = wr*b.i + wi*b.r;
                fft[i].r = a.r + tr;
                fft[i].i = a.i + ti;
                fft[k].r = a.r - tr;
                fft[k].i = a.i - ti;
            }
            r = wr * rot.r - wi * rot.i;
            wi = wr * rot.i + wi * rot.r;
            wr = r;
        }
    }
    r = fft[0].r + fft[0].i;
    powers[0] = r*r;
    r = fft[0].r - fft[0].i;
    powers[FFT_HALF] = r*r;
    rot = real_rotation;
    wr = rot.r;
    wi = rot.i;
    for (k = 1; k < FFT_HALF; k++) {
        a = fft[k];
        b = fft[FFT_HALF-k];
        er = (a.r + b.r) * 0.5f;
        ei = (a.i - b.i) * 0.5f;
        or = (a.i + b.i) * 0.5f;
        oi = (b.r - a.r) * 0.5f;
        r = er + wr*or - wi*oi;
        im = ei + wr*oi + wi*or;
        powers[k] = r*r + im*im;
        r = wr*rot.r - wi*rot.i;
        wi = wr*rot.i + wi*rot.r;
        wr = r;
    }
}

static void update_frequency_axis(void)
{
    const int left = (PLAYER_UI_WIDTH - GRAPH_W) / 2 + GRAPH_EDGE;
    const int width = BANDS - 1;
    unsigned i, band, hz, tenths;
    int x, label_x;
    for (i = 0; i < AXIS_TICKS; i++) {
        band = i * BANDS / (AXIS_TICKS - 1);
        hz = (band * frequency_span + BANDS / 2) / BANDS;
        x = left + (int)(i * width / (AXIS_TICKS - 1));
        label_x = x - 34;
        if (label_x < 6) label_x = 6;
        if (label_x > PLAYER_UI_WIDTH - 74) label_x = PLAYER_UI_WIDTH - 74;
        if (i == 0) lv_obj_set_style_text_align(tick_label[i], LV_TEXT_ALIGN_LEFT, 0);
        if (i == AXIS_TICKS - 1) lv_obj_set_style_text_align(tick_label[i], LV_TEXT_ALIGN_RIGHT, 0);
        if (hz >= 1000) {
            tenths = (hz + 50) / 100;
            if (tenths % 10) lv_label_set_text_fmt(tick_label[i], "%u.%u kHz", tenths / 10, tenths % 10);
            else lv_label_set_text_fmt(tick_label[i], "%u kHz", tenths / 10);
        } else {
            lv_label_set_text_fmt(tick_label[i], "%u Hz", hz);
        }
        lv_obj_align(tick_mark[i], LV_ALIGN_TOP_LEFT, x, GRAPH_TOP + GRAPH_H);
        lv_obj_align(tick_label[i], LV_ALIGN_TOP_LEFT, label_x, GRAPH_TOP + GRAPH_H + 6);
    }
}

static void configure_bands(unsigned sample_rate)
{
    unsigned band, start, stop, span = sample_rate / 2;
    if (span > 20000) span = 20000;
    for (band = 0; band < BANDS; band++) {
        start = (unsigned)((uint64_t)band * span * FFT_N / ((uint64_t)sample_rate * BANDS));
        stop = (unsigned)((uint64_t)(band + 1) * span * FFT_N / ((uint64_t)sample_rate * BANDS));
        if (!start) start = 1;
        if (stop <= start) stop = start + 1;
        if (stop > FFT_HALF + 1) stop = FFT_HALF + 1;
        low_band[band] = start;
        high_band[band] = stop;
    }
    if (span != frequency_span) {
        frequency_span = span;
        update_frequency_axis();
    }
    band_rate = sample_rate;
    frames = head = 0;
    clear_plot();
}

static void save_bands(void)
{
    unsigned band, bin, lo, hi, mid, max_level = 0, first = BANDS, last = 0;
    float power;
    uint8_t *row = history + head * BANDS;
    for (band = 0; band < BANDS; band++) {
        power = 0;
        for (bin = low_band[band]; bin < high_band[band]; bin++) power += powers[bin];
        lo = 0;
        hi = 256;
        while (hi-lo > 1) {
            mid = (hi+lo)/2;
            if (power >= power_level[mid]) lo = mid;
            else hi = mid;
        }
        row[band] = lo;
        if (lo) {
            if (first == BANDS) first = band;
            last = band;
            if (lo > max_level) max_level = lo;
        }
    }
    peaks[head] = elevation[max_level];
    ink_left[head] = first;
    ink_right[head] = last + (last + 1 < BANDS);
    head = (head + 1) % HISTORY;
    if (frames < HISTORY) frames++;
}

/* Match the whole-pixel rise of the scrolling origin across this age. */
static int depth_y(int depth)
{
    return (depth + TIME_ROWS_PER_PIXEL - 1 - time_phase) / TIME_ROWS_PER_PIXEL;
}

/* A history step changes the coordinate origin, not the stored pixels. */
static void trace(const uint8_t *row, unsigned slot, int depth, int erase)
{
    int base = FRONT_BASE - depth_y(depth);
    int x, y, top, bottom, source_y, previous_y = base;
    int source_x = origin_x + GRAPH_EDGE + depth * TIME_STEP_X;
    unsigned value, previous_value = 0;
    unsigned token = slot + 1;
    unsigned color, index;
    if (source_x >= GRAPH_W) source_x -= GRAPH_W;
    for (x = 0; x < BANDS; x++) {
        value = row[x];
        y = base - elevation[value];
        if (value || previous_value) {
            top = x && previous_y < y ? previous_y : y;
            bottom = x && previous_y > y ? previous_y : y;
            source_y = top + origin_y;
            if (source_y >= GRAPH_H) source_y -= GRAPH_H;
            index = source_y * GRAPH_W + source_x;
            for (;;) {
                if (erase) {
                    if (owners[index] == token) { owners[index] = 0; graph[index] = 0; }
                } else {
                    color = level_at_height[base - top];
                    if (top == y && value) color = value;
                    else if (top == previous_y && previous_value) color = previous_value;
                    owners[index] = token;
                    graph[index] = color;
                }
                if (top++ == bottom) break;
                if (++source_y == GRAPH_H) {
                    source_y = 0;
                    index = source_x;
                } else {
                    index += GRAPH_W;
                }
            }
        }
        previous_y = y;
        previous_value = value;
        if (++source_x == GRAPH_W) source_x = 0;
    }

}

static void plot_axes(int y, int x, int count, lv_color_t *out)
{
    int i, axis_x;
    const int edge = GRAPH_EDGE - 1;
    if (y == FRONT_BASE) {
        for (i = 0; i < count; i++) {
            if (x + i >= edge && x + i <= edge + BANDS && out[i].full == palette[0])
                out[i].full = axis_color;
        }
    } else if (y < FRONT_BASE) {
        axis_x = edge - x;
        if (y >= FRONT_BASE - MAX_ELEVATION && axis_x >= 0 && axis_x < count &&
            out[axis_x].full == palette[0]) out[axis_x].full = axis_color;
        if (y >= FRONT_BASE - TIME_RISE) {
            int x_end = (FRONT_BASE - y) * TIME_ROWS_PER_PIXEL * TIME_STEP_X;
            if (x_end > TIME_SWEEP) x_end = TIME_SWEEP;
            axis_x += x_end;
            for (i = 0; i > -TIME_ROWS_PER_PIXEL * TIME_STEP_X; i--) {
                if (axis_x + i >= 0 && axis_x + i < count && out[axis_x + i].full == palette[0])
                    out[axis_x + i].full = axis_color;
            }
        }
    }
}

static int dma_done(uint32_t mask, volatile uint32_t *reg)
{
    uint32_t start = DWT->CYCCNT;
    while (*reg & mask) {
        if (DWT->CYCCNT - start > SystemCoreClock / 25u) {
            RCC_AHB1PeriphResetCmd(RCC_AHB1Periph_DMA2D, ENABLE);
            RCC_AHB1PeriphResetCmd(RCC_AHB1Periph_DMA2D, DISABLE);
            v6_plot_dma2d_errors++;
            return 0;
        }
    }
    if (DMA2D->ISR & (DMA2D_FLAG_CE | DMA2D_FLAG_CAE | DMA2D_FLAG_TE)) {
        v6_plot_dma2d_errors++;
        DMA2D->IFCR = 0x3fu;
        return 0;
    }
    return 1;
}

static int plot_dma2d(int x, int y, int width, int rows, int stride, lv_color_t *dest)
{
    int sx = x + origin_x, sy = y + origin_y;
    int first_width, first_rows, i, j, w, h;
    if (sx >= GRAPH_W) sx -= GRAPH_W;
    if (sy >= GRAPH_H) sy -= GRAPH_H;
    first_width = GRAPH_W - sx;
    if (first_width > width) first_width = width;
    first_rows = GRAPH_H - sy;
    if (first_rows > rows) first_rows = rows;

    DMA2D->IFCR = 0x3fu;
    DMA2D->CR = DMA2D_M2M_PFC;
    DMA2D->FGCMAR = (uint32_t)clut;
    DMA2D->FGPFCCR = CM_L8 | (255u << 8) | DMA2D_FGPFCCR_START;
    if (!dma_done(DMA2D_FGPFCCR_START, &DMA2D->FGPFCCR)) return 0;
    DMA2D->OPFCCR = DMA2D_RGB565;
    for (j = 0; j < rows; j += h) {
        h = j ? rows - first_rows : first_rows;
        for (i = 0; i < width; i += w) {
            w = i ? width - first_width : first_width;
            DMA2D->IFCR = 0x3fu;
            DMA2D->FGMAR = (uint32_t)(graph + (j ? 0 : sy) * GRAPH_W + (i ? 0 : sx));
            DMA2D->FGOR = GRAPH_W - w;
            DMA2D->OMAR = (uint32_t)(dest + j * stride + i);
            DMA2D->OOR = stride - w;
            DMA2D->NLR = ((uint32_t)w << 16) | h;
            __DMB();
            DMA2D->CR |= DMA2D_CR_START;
            if (!dma_done(DMA2D_CR_START, &DMA2D->CR)) return 0;
            v6_plot_dma2d_operations++;
        }
    }
    return 1;
}

static void plot_software(int x, int y, int count, lv_color_t *dest)
{
    int sx = x + origin_x, sy = y + origin_y, i;
    if (sx >= GRAPH_W) sx -= GRAPH_W;
    if (sy >= GRAPH_H) sy -= GRAPH_H;
    for (i = 0; i < count; i++) {
        dest[i].full = palette[graph[sy * GRAPH_W + sx]];
        if (++sx == GRAPH_W) sx = 0;
    }
}

static void paint_plot(lv_event_t *event)
{
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(event);
    lv_area_t plot, clip;
    lv_color_t *dst;
    int y, width, stride, fast;
    lv_obj_get_coords(view, &plot);
    if (!ctx || !ctx->buf || !_lv_area_intersect(&clip, &plot, ctx->clip_area)) return;
    if (ctx->wait_for_finish) ctx->wait_for_finish(ctx);
    width = lv_area_get_width(&clip);
    stride = lv_area_get_width(ctx->buf_area);
    dst = (lv_color_t *)ctx->buf + (clip.y1 - ctx->buf_area->y1) * stride +
          clip.x1 - ctx->buf_area->x1;
    fast = plot_dma2d(clip.x1 - plot.x1, clip.y1 - plot.y1, width,
                     lv_area_get_height(&clip), stride, dst);
    for (y = clip.y1; y <= clip.y2; y++) {
        lv_color_t *row = dst + (y - clip.y1) * stride;
        if (!fast) plot_software(clip.x1 - plot.x1, y - plot.y1, width, row);
        plot_axes(y - plot.y1, clip.x1 - plot.x1, width, row);
    }
}

static void write_plot(int top, int left, int right)
{
    lv_area_t area;
    if (right < left || !lv_obj_is_visible(view)) return;
    lv_obj_get_coords(view, &area);
    area.x2 = area.x1 + right;
    area.x1 += left;
    area.y2 = area.y1 + FRONT_BASE;
    area.y1 += top;
    spectrum_write_pixels = (FRONT_BASE - top + 1) * (right - left + 1);
    lv_obj_invalidate_area(view, &area);
}

static lv_obj_t *spectrum_key_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text_static(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(PLAYER_LIGHT_UI ? 0x364957 : 0xB6C6CE), 0);
    return label;
}

static lv_obj_t *spectrum_swatch(lv_obj_t *parent, lv_color_t color, int w, int h)
{
    lv_obj_t *swatch = lv_obj_create(parent);
    lv_obj_remove_style_all(swatch);
    lv_obj_clear_flag(swatch, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(swatch, w, h);
    lv_obj_set_style_bg_color(swatch, color, 0);
    lv_obj_set_style_bg_opa(swatch, LV_OPA_COVER, 0);
    return swatch;
}

#define POWER_AXIS_X (PLAYER_UI_WIDTH - 54)
#define POWER_AXIS_TICKS 5
#define POWER_LABEL_SPACING 18
static lv_obj_t *power_spine, *power_marks[POWER_AXIS_TICKS], *power_labels[POWER_AXIS_TICKS];

static int power_axis_y(int db)
{
    unsigned level = 1 + (db - DISPLAY_FLOOR_DB) * 254u /
                         (DISPLAY_CEILING_DB - DISPLAY_FLOOR_DB);
    return GRAPH_TOP + FRONT_BASE - (db == DISPLAY_FLOOR_DB ? 0 : elevation[level]);
}

static void place_power_tick(unsigned i, int db, int y, int label_y)
{
    lv_obj_align(power_marks[i], LV_ALIGN_TOP_LEFT, POWER_AXIS_X, y);
    lv_obj_align(power_labels[i], LV_ALIGN_TOP_LEFT, POWER_AXIS_X + 9, label_y - 8);
    lv_label_set_text_fmt(power_labels[i], "%d", db);
    lv_obj_clear_flag(power_marks[i], LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(power_labels[i], LV_OBJ_FLAG_HIDDEN);
}

static void update_power_axis(void)
{
    static const int middle[] = {-20, -40, -60};
    int top = power_axis_y(color_ceiling), bottom = power_axis_y(color_floor);
    int top_label = top, bottom_label = bottom, last, y;
    unsigned i, n = 1;
    lv_obj_align(power_spine, LV_ALIGN_TOP_LEFT, POWER_AXIS_X, top);
    lv_obj_set_height(power_spine, bottom - top + 1);
    if (bottom - top < POWER_LABEL_SPACING) {
        bottom_label = LV_MIN(GRAPH_TOP + FRONT_BASE, top + POWER_LABEL_SPACING);
        top_label = bottom_label - POWER_LABEL_SPACING;
    }
    place_power_tick(0, color_ceiling, top, top_label);
    last = top_label;
    for (i = 0; i < sizeof middle / sizeof middle[0]; i++) {
        if (middle[i] >= color_ceiling || middle[i] <= color_floor) continue;
        y = power_axis_y(middle[i]);
        if (y - last < POWER_LABEL_SPACING || bottom_label - y < POWER_LABEL_SPACING) continue;
        place_power_tick(n++, middle[i], y, y);
        last = y;
    }
    place_power_tick(n++, color_floor, bottom, bottom_label);
    for (; n < POWER_AXIS_TICKS; n++) {
        lv_obj_add_flag(power_marks[n], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(power_labels[n], LV_OBJ_FLAG_HIDDEN);
    }
}

static void create_power_axis(lv_obj_t *parent)
{
    lv_color_t color = lv_color_hex(PLAYER_LIGHT_UI ? 0x526877 : 0x71858D);
    lv_obj_t *unit = spectrum_key_label(parent, "dB rel.");
    unsigned i;
    lv_obj_align(unit, LV_ALIGN_TOP_RIGHT, -12, GRAPH_TOP + 34);
    power_spine = spectrum_swatch(parent, color, 1, 1);
    for (i = 0; i < POWER_AXIS_TICKS; i++) {
        power_marks[i] = spectrum_swatch(parent, color, 6, 1);
        power_labels[i] = spectrum_key_label(parent, "");
    }
    update_power_axis();
}

static void create_frequency_key(lv_obj_t *parent)
{
    lv_obj_t *key, *part;
    unsigned i;
    for (i = 0; i < AXIS_TICKS; i++) {
        tick_label[i] = spectrum_key_label(parent, "");
        lv_obj_set_width(tick_label[i], 68);
        lv_obj_set_style_text_align(tick_label[i], LV_TEXT_ALIGN_CENTER, 0);
        tick_mark[i] = spectrum_swatch(parent, lv_color_hex(PLAYER_LIGHT_UI ? 0x526877 : 0x71858D), 1, 4);
    }
    part = spectrum_swatch(parent, lv_color_hex(PLAYER_LIGHT_UI ? 0x71858D : 0x496068), BANDS, 1);
    lv_obj_align(part, LV_ALIGN_TOP_LEFT, (PLAYER_UI_WIDTH - GRAPH_W) / 2 + GRAPH_EDGE, GRAPH_TOP + GRAPH_H);
    update_frequency_axis();

    key = lv_obj_create(parent);
    lv_obj_remove_style_all(key);
    lv_obj_clear_flag(key, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(key, GRAPH_W, 22);
    lv_obj_align(key, LV_ALIGN_TOP_MID, 0, GRAPH_TOP + GRAPH_H + 26);
    color_floor_label = spectrum_key_label(key, "");
    lv_label_set_text_fmt(color_floor_label, "%d dB", color_floor);
    lv_obj_align(color_floor_label, LV_ALIGN_LEFT_MID, 2, 0);
    part = lv_img_create(key);
    lv_img_set_src(part, &color_key_image);
    lv_obj_align(part, LV_ALIGN_LEFT_MID, 54, 0);
    color_ceiling_label = spectrum_key_label(key, "");
    lv_label_set_text_fmt(color_ceiling_label, "%d dB rel.", color_ceiling);
    lv_obj_align(color_ceiling_label, LV_ALIGN_LEFT_MID, 204, 0);

    part = spectrum_key_label(key, "Color");
    lv_obj_align(part, LV_ALIGN_LEFT_MID, 300, 0);
    color_slider = lv_slider_create(key);
    lv_obj_set_size(color_slider, 182, 8);
    lv_obj_align(color_slider, LV_ALIGN_LEFT_MID, 352, 0);
    lv_obj_set_ext_click_area(color_slider, 8);
    lv_slider_set_mode(color_slider, LV_SLIDER_MODE_RANGE);
    lv_slider_set_range(color_slider, DISPLAY_FLOOR_DB, DISPLAY_CEILING_DB);
    lv_slider_set_value(color_slider, color_ceiling, LV_ANIM_OFF);
    lv_slider_set_left_value(color_slider, color_floor, LV_ANIM_OFF);
    history_label = spectrum_key_label(key, "History 0.0 s   |   Older: up-right");
    lv_obj_align(history_label, LV_ALIGN_RIGHT_MID, -2, 0);
}

lv_obj_t *spectrum_create(lv_obj_t *parent)
{
    if (!graph || !owners || !fft || !window || !ring || !powers || !history) return 0;
    lv_obj_set_style_pad_all(parent, 0, 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    view = lv_obj_create(parent);
    lv_obj_remove_style_all(view);
    lv_obj_clear_flag(view, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(view, GRAPH_W, GRAPH_H);
    lv_obj_align(view, LV_ALIGN_TOP_MID, 0, GRAPH_TOP);
    lv_obj_add_event_cb(view, paint_plot, LV_EVENT_DRAW_MAIN, NULL);
    create_frequency_key(parent);
    create_power_axis(parent);
    return view;
}

static void update_color_range(void)
{
    int lower = lv_slider_get_left_value(color_slider);
    int upper = lv_slider_get_value(color_slider);
    if (upper <= lower) {
        if (upper != color_ceiling && lower > DISPLAY_FLOOR_DB) {
            lv_slider_set_left_value(color_slider, --lower, LV_ANIM_OFF);
        } else if (upper < DISPLAY_CEILING_DB) {
            lv_slider_set_value(color_slider, ++upper, LV_ANIM_OFF);
        } else {
            lv_slider_set_left_value(color_slider, --lower, LV_ANIM_OFF);
        }
    }
    if (lower == color_floor && upper == color_ceiling) return;
    color_floor = lower;
    color_ceiling = upper;
    lv_label_set_text_fmt(color_floor_label, "%d dB", color_floor);
    lv_label_set_text_fmt(color_ceiling_label, "%d dB rel.", color_ceiling);
    update_color_palette();
    update_power_axis();
    lv_obj_invalidate(view);
}

void spectrum_update(void)
{
    uint32_t now = lv_tick_get(), started;
    unsigned sample_rate, slot, depth, index;
    int old_top, old_left, old_right, top, left, right;
    if (!view || !enabled) return;
    update_color_range();
    if (!player_active || player_paused || now - updated < UPDATE_INTERVAL_MS) return;
    started = DWT->CYCCNT;
    sample_rate = snapshot();
    if (!sample_rate) return;
    updated = now;
    if (sample_rate != band_rate) configure_bands(sample_rate);
    transform();
    perf_end(PERF_FFT, started);

    started = DWT->CYCCNT;
    old_top = visible_top;
    old_left = visible_left;
    old_right = visible_right;
    slot = head;
    if (frames == HISTORY) trace(history + slot * BANDS, slot, HISTORY - 1, 1);
    origin_x -= TIME_STEP_X;
    if (origin_x < 0) origin_x += GRAPH_W;
    if (++time_phase == TIME_ROWS_PER_PIXEL) {
        time_phase = 0;
        if (++origin_y == GRAPH_H) origin_y = 0;
    }
    history_tick[slot] = now;
    save_bands();
    trace(history + slot * BANDS, slot, 0, 0);
    if (now - history_label_tick >= 1000u) {
        unsigned oldest = (head + HISTORY - frames) % HISTORY;
        uint32_t span_tenths = (now - history_tick[oldest]) / 100u;
        lv_label_set_text_fmt(history_label, "History %u.%u s   |   Older: up-right",
                              (unsigned)(span_tenths / 10), (unsigned)(span_tenths % 10));
        history_label_tick = now;
    }
    visible_top = FRONT_BASE;
    visible_left = GRAPH_W;
    visible_right = -1;
    for (depth = 0; depth < frames; depth++) {
        index = (head + HISTORY - 1 - depth) % HISTORY;
        if (ink_left[index] == BANDS) continue;
        top = FRONT_BASE - depth_y((int)depth) - peaks[index];
        left = GRAPH_EDGE + (int)depth * TIME_STEP_X + ink_left[index];
        right = GRAPH_EDGE + (int)depth * TIME_STEP_X + ink_right[index];
        if (top < visible_top) visible_top = top;
        if (left < visible_left) visible_left = left;
        if (right > visible_right) visible_right = right;
    }
    spectrum_render_cycles = DWT->CYCCNT - started;
    perf_end(PERF_MESH, started);
    write_plot(old_top < visible_top ? old_top : visible_top,
               old_left < visible_left ? old_left : visible_left,
               old_right > visible_right ? old_right : visible_right);
}
