#include "player.h"
#include "media_ui.h"
#include "perf.h"
#include "ff.h"
#include "mp3dec.h"
#include "i2s.h"
#include "wm8978.h"
#include <math.h>
#include <string.h>

#define MAX_SAMPLES 2304
#define INPUT_BYTES 4096
#define BANDS 5

typedef struct {
    float b0, b1, b2, a1, a2;
    float z1[2], z2[2];
} Filter;

static const float hz[BANDS] = {80, 250, 1000, 3500, 9000};
static volatile int target[BANDS];
static volatile float bass_target;
static float bass_gain, low[2];
static float bass_alpha, bass_recover;
static unsigned bass_hold;

void player_bass_set(int enabled, unsigned strength)
{
    if (strength > 100) strength = 100;
    bass_target = enabled ? (float)strength / 100.0f : 0;
}

/* Filter a linked stereo pair. Keep the original signal and add the low band. */
static void bass_pair(float pair[2])
{
    float peak, margin, permitted;
    unsigned ch;
    for (ch = 0; ch < 2; ch++) low[ch] += bass_alpha * (pair[ch] - low[ch]);
    peak = fmaxf(fabsf(pair[0]), fabsf(pair[1]));
    margin = 32000.0f - peak;
    if (margin < 0) margin = 0;
    permitted = margin / (1.0f + fmaxf(fabsf(low[0]), fabsf(low[1])));
    if (permitted > bass_target) permitted = bass_target;
    if (bass_gain > permitted && permitted < bass_target) {
        bass_gain = permitted;
        bass_hold = player_rate / 50;
    } else if (bass_hold) {
        bass_hold--;
    } else {
        bass_gain += bass_recover * (permitted - bass_gain);
    }
    for (ch = 0; ch < 2; ch++) pair[ch] += bass_gain * low[ch];
}
static float gain[BANDS], headroom;
static Filter eq[BANDS];
static FIL audio_file;
static HMP3Decoder decoder;
static unsigned char input[INPUT_BYTES];
static short decoded[MAX_SAMPLES], processed[MAX_SAMPLES], dma[2][MAX_SAMPLES];
static unsigned char *cursor;
static int remaining, eof, channels, drained;
static unsigned samples, served;
static volatile unsigned played_samples;
static volatile unsigned slot_has_audio[2];
static int pending, read_stream_info;
static uint32_t stream_start, stream_bytes, stream_bitrate;
static uint8_t seek_toc[100];
static int has_toc;
volatile uint32_t player_duration_ms;
volatile int player_finished;
char player_title[144], player_artist[144];
volatile unsigned player_period;
volatile unsigned player_rate, player_seconds, player_underruns;
volatile int player_active, player_paused, player_failed;
static TaskHandle_t audio_owner;

void player_set_task(TaskHandle_t task)
{
    audio_owner = task;
}

void player_eq(unsigned band, int db)
{
    if (band < BANDS && db >= -12 && db <= 12) target[band] = db;
}

void player_volume(unsigned level)
{
    if (level > 63) level = 63;
    WM8978_HPvol_Set(level, level);
    WM8978_SPKvol_Set(level);
}

static void filter_block(short *out)
{
    unsigned i, b, ch;
    float peak = 0;
    float x, y, w, a, alpha, norm, db, pair[2];
    for (b = 0; b < BANDS; b++) {
        db = (hz[b] < 0.47f * player_rate ? target[b] : 0) - gain[b];
        if (db > 1) db = 1;
        if (db < -1) db = -1;
        gain[b] += db;
        if (gain[b] > 0) peak += gain[b];
        w = 6.2831853f * hz[b] / player_rate;
        if (w > 2.95f) w = 2.95f;
        a = powf(10.0f, gain[b] / 40.0f);
        alpha = sinf(w) * 0.5f;
        norm = 1.0f / (1.0f + alpha/a);
        eq[b].b0 = (1 + alpha*a)*norm;
        eq[b].b1 = -2*cosf(w)*norm;
        eq[b].b2 = (1 - alpha*a)*norm;
        eq[b].a1 = eq[b].b1;
        eq[b].a2 = (1 - alpha/a)*norm;
    }
    db = powf(10.0f, -peak/20.0f);
    w = (db - headroom) / (samples/2);
    for (i = 0; i < samples; i++) {
        ch = i & 1;
        if (!ch) headroom += w;
        x = decoded[channels == 1 ? i/2 : i] * headroom;
        for (b = 0; b < BANDS; b++) {
            y = eq[b].b0*x + eq[b].z1[ch];
            eq[b].z1[ch] = eq[b].b1*x - eq[b].a1*y + eq[b].z2[ch];
            eq[b].z2[ch] = eq[b].b2*x - eq[b].a2*y;
            x = y;
        }
        pair[ch] = x;
        if (ch) {
            bass_pair(pair);
            for (ch = 0; ch < 2; ch++) {
                x = pair[ch];
                if (x > 32767) x = 32767;
                if (x < -32768) x = -32768;
                out[i - 1 + ch] = (short)x;
            }
        }
    }
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t synchsafe(const uint8_t *p)
{
    return ((uint32_t)(p[0] & 127) << 21) | ((uint32_t)(p[1] & 127) << 14) |
           ((uint32_t)(p[2] & 127) << 7) | (p[3] & 127);
}

static unsigned append_utf8(char *out, unsigned used, unsigned room, uint32_t cp)
{
    if (used + 4 >= room) return used;
    if (cp < 0x80) out[used++] = cp;
    else if (cp < 0x800) {
        out[used++] = 0xc0 | (cp >> 6);
        out[used++] = 0x80 | (cp & 63);
    } else if (cp < 0x10000) {
        out[used++] = 0xe0 | (cp >> 12);
        out[used++] = 0x80 | ((cp >> 6) & 63);
        out[used++] = 0x80 | (cp & 63);
    } else {
        out[used++] = 0xf0 | (cp >> 18);
        out[used++] = 0x80 | ((cp >> 12) & 63);
        out[used++] = 0x80 | ((cp >> 6) & 63);
        out[used++] = 0x80 | (cp & 63);
    }
    return used;
}

/* Some Chinese ID3 tags use CP936 while declaring ISO-8859-1. */
static int uses_gbk(const uint8_t *in, unsigned len)
{
    unsigned i = 0, pairs = 0;
    while (i < len && in[i]) {
        uint8_t hi = in[i++];
        if (hi < 0x80) continue;
        if (i >= len || in[i] < 0x80 || !ff_convert((hi << 8) | in[i], 1))
            return 0;
        pairs++;
        i++;
    }
    return pairs >= 2;
}

static void tag_text(char *out, unsigned room, const uint8_t *in, unsigned len)
{
    unsigned encoding, used = 0, i = 0, extra, j, le = 0;
    uint32_t cp, low;
    if (!len) return;
    encoding = *in++;
    len--;
    if (encoding == 0 && uses_gbk(in, len)) encoding = 4;
    if (encoding == 1 && len >= 2) {
        le = in[0] == 0xff && in[1] == 0xfe;
        i = 2;
    }
    while (i < len && used + 4 < room) {
        if (encoding == 1 || encoding == 2) {
            if (i + 1 >= len) break;
            cp = (in[i + le] << 8) | in[i + !le];
            i += 2;
            if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < len) {
                low = (in[i + le] << 8) | in[i + !le];
                if (low >= 0xdc00 && low <= 0xdfff) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00;
                    i += 2;
                }
            }
            if (cp >= 0xd800 && cp <= 0xdfff) cp = 0xfffd;
        } else {
            cp = in[i++];
            if (encoding == 3 && cp >= 0x80) {
                extra = cp < 0xc2 ? 0 : cp <= 0xdf ? 1 : cp <= 0xef ? 2 : cp <= 0xf4 ? 3 : 0;
                if (!extra || i + extra > len) break;
                cp &= (1u << (6 - extra)) - 1;
                for (j = 0; j < extra && (in[i] & 0xc0) == 0x80; j++)
                    cp = (cp << 6) | (in[i++] & 63);
                if (j != extra) break;
            } else if (encoding == 4 && cp >= 0x80) {
                unsigned high = cp << 8;
                cp = ff_convert(high | in[i++], 1);
            } else if (encoding != 0 && encoding != 3 && encoding != 4) break;
        }
        if (!cp) break;
        if (cp >= 32 && cp <= 0x10ffff) used = append_utf8(out, used, room, cp);
    }
    out[used] = 0;
}

static void read_id3(const uint8_t *bytes, unsigned size)
{
    uint32_t end, offset = 10, len;
    unsigned version = bytes[3];
    if (version != 3 && version != 4) return;
    if (bytes[5] & 0xc0) return; /* Skip extended or unsynchronised tags. */
    end = 10 + synchsafe(bytes + 6);
    if (end > size) end = size;
    while (offset + 10 <= end && bytes[offset]) {
        const uint8_t *frame = bytes + offset;
        len = version == 4 ? synchsafe(frame + 4) : be32(frame + 4);
        if (!len || len > end - offset - 10) break;
        if (!frame[9]) {
            if (!memcmp(frame, "TIT2", 4)) tag_text(player_title, sizeof player_title, frame + 10, len);
            if (!memcmp(frame, "TPE1", 4)) tag_text(player_artist, sizeof player_artist, frame + 10, len);
        }
        offset += 10 + len;
    }
}

static void read_mp3_info(const uint8_t *frame, unsigned length, const MP3FrameInfo *info,
                          uint32_t file_offset)
{
    unsigned i, side, offset;
    uint32_t flags, frames = 0, size;
    stream_start = file_offset;
    stream_bytes = audio_file.fsize - stream_start;
    stream_bitrate = info->bitrate;
    has_toc = 0;
    if (length >= 4) {
        side = (frame[1] & 0x18) == 0x18 ? (info->nChans == 1 ? 17 : 32) :
                                           (info->nChans == 1 ? 9 : 17);
        offset = 4 + (!(frame[1] & 1) ? 2 : 0) + side;
        if (offset + 8 <= length &&
            (!memcmp(frame + offset, "Xing", 4) || !memcmp(frame + offset, "Info", 4))) {
            flags = be32(frame + offset + 4);
            offset += 8;
            if ((flags & 1) && offset + 4 <= length) {
                frames = be32(frame + offset);
                offset += 4;
            }
            if ((flags & 2) && offset + 4 <= length) {
                size = be32(frame + offset);
                if (size && size <= stream_bytes) stream_bytes = size;
                offset += 4;
            }
            if ((flags & 4) && offset + sizeof seek_toc <= length) {
                memcpy(seek_toc, frame + offset, sizeof seek_toc);
                has_toc = 1;
                for (i = 1; i < sizeof seek_toc; i++)
                    if (seek_toc[i] < seek_toc[i - 1]) has_toc = 0;
            }
        } else if (length >= 54 && !memcmp(frame + 36, "VBRI", 4)) {
            size = be32(frame + 46);
            if (size && size <= stream_bytes) stream_bytes = size;
            frames = be32(frame + 50);
        }
    }
    player_duration_ms = frames ? (uint32_t)((uint64_t)frames * (info->outputSamps / info->nChans) *
                                             1000u / info->samprate) :
                         stream_bitrate ? (uint32_t)((uint64_t)stream_bytes * 8000u / stream_bitrate) : 0;
}

static uint32_t seek_offset(uint32_t ms)
{
    uint32_t share, index, blend, a, b;
    if (!player_duration_ms) return stream_start;
    if (!has_toc) return stream_start + (uint32_t)((uint64_t)stream_bytes * ms / player_duration_ms);
    share = (uint32_t)((uint64_t)ms * 10000u / player_duration_ms);
    if (share >= 10000u) return stream_start + stream_bytes - 1;
    index = share / 100u;
    blend = share % 100u;
    a = seek_toc[index];
    b = index == 99 ? 256 : seek_toc[index + 1];
    return stream_start + (uint32_t)((uint64_t)stream_bytes * (a * 100u + (b - a) * blend) / 25600u);
}

static int decode_frame(void)
{
    MP3FrameInfo info;
    int offset, result, before;
    UINT read;
    unsigned char *frame_start;
    uint32_t start;
    for (;;) {
        if (!eof && remaining < INPUT_BYTES/2) {
            memmove(input, cursor, remaining);
            if (f_read(&audio_file, input + remaining, INPUT_BYTES - remaining, &read) != FR_OK)
                return -1;
            eof = read < INPUT_BYTES - remaining;
            remaining += read;
            cursor = input;
        }
        if (remaining < 4) return 0;
        offset = MP3FindSyncWord(cursor, remaining);
        if (offset < 0) {
            if (eof) return 0;
            cursor += remaining - 1;
            remaining = 1;
            continue;
        }
        cursor += offset;
        remaining -= offset;
        if (remaining < 38) {
            if (eof) return 0;
            continue;
        }
        if (offset && remaining < INPUT_BYTES / 2 && !eof) continue;
        before = remaining;
        frame_start = cursor;
        start = DWT->CYCCNT;
        result = MP3Decode(decoder, &cursor, &remaining, decoded, 0);
        perf_end(PERF_DECODE, start);
        if (!result) {
            MP3GetLastFrameInfo(decoder, &info);
            channels = info.nChans;
            if ((channels != 1 && channels != 2) || info.outputSamps <= 0 ||
                info.outputSamps / channels * 2 > MAX_SAMPLES || info.samprate <= 0)
                return -1;
            if (samples && (player_rate != (unsigned)info.samprate ||
                samples != (unsigned)(info.outputSamps / channels * 2))) return -1;
            if (read_stream_info) {
                read_mp3_info(frame_start, before - remaining, &info, audio_file.fptr - before);
                read_stream_info = 0;
            }
            player_rate = info.samprate;
            samples = info.outputSamps / channels * 2;
            return 1;
        }
        if (remaining >= before || remaining < 0 ||
            cursor != frame_start + (before - remaining)) {
            cursor = frame_start + 1;
            remaining = before - 1;
        }
    }
}

static void dma_complete(void)
{
    BaseType_t wake = pdFALSE;
    unsigned slot = (DMA2_Stream5->CR & DMA_SxCR_CT) ? 0 : 1;
    if (slot_has_audio[slot]) played_samples += samples / 2;
    player_period++;
    if (audio_owner) vTaskNotifyGiveFromISR(audio_owner, &wake);
    portYIELD_FROM_ISR(wake);
}

uint32_t player_milliseconds(void)
{
    unsigned count, rate;
    taskENTER_CRITICAL();
    count = played_samples;
    rate = player_rate;
    taskEXIT_CRITICAL();
    return rate ? (uint32_t)((uint64_t)count * 1000 / rate) : 0;
}

void player_stop(void)
{
    if (!decoder) return;
    I2S_Play_Stop();
    MP3FreeDecoder(decoder);
    decoder = 0;
    f_close(&audio_file);
    player_active = 0;
}

int player_open_at(const TCHAR *path, uint32_t milliseconds, int paused)
{
    UINT read;
    uint32_t skip, preroll, target_offset;
    player_stop();
    player_finished = 0;
    player_failed = 1;
    player_duration_ms = 0;
    player_title[0] = player_artist[0] = 0;
    played_samples = player_seconds = 0;
    if (f_open(&audio_file, path, FA_READ) != FR_OK) return 0;
    decoder = MP3InitDecoder();
    if (!decoder) {
        f_close(&audio_file);
        return 0;
    }
    if (f_read(&audio_file, input, sizeof input, &read) != FR_OK) goto failed;
    skip = 0;
    if (read >= 10 && !memcmp(input, "ID3", 3)) {
        skip = 10 + synchsafe(input + 6);
        read_id3(input, read);
        if (input[3] == 4 && (input[5]&16)) skip += 10;
    }
    if (skip >= audio_file.fsize || f_lseek(&audio_file, skip) != FR_OK) goto failed;
    cursor = input;
    remaining = eof = drained = player_paused = 0;
    samples = player_seconds = played_samples = player_period = served = 0;
    slot_has_audio[0] = slot_has_audio[1] = 0;
    memset(eq, 0, sizeof eq);
    memset(gain, 0, sizeof gain);
    headroom = 1.0f;
    read_stream_info = 1;
    if (decode_frame() != 1) goto failed;
    if (milliseconds && player_duration_ms > 250) {
        if (milliseconds > player_duration_ms - 250) milliseconds = player_duration_ms - 250;
        target_offset = seek_offset(milliseconds);
        preroll = milliseconds > 160 ? milliseconds - 160 : 0;
        if (f_lseek(&audio_file, seek_offset(preroll)) != FR_OK) goto failed;
        MP3FreeDecoder(decoder);
        decoder = MP3InitDecoder();
        if (!decoder) {
            f_close(&audio_file);
            return 0;
        }
        cursor = input;
        remaining = eof = 0;
        do {
            if (decode_frame() != 1) goto failed;
        } while (audio_file.fptr - remaining < target_offset);
        played_samples = (unsigned)((uint64_t)milliseconds * player_rate / 1000u);
        player_seconds = milliseconds / 1000u;
    }
    bass_alpha = 1.0f - expf(-6.2831853f * 100.0f / player_rate);
    bass_recover = 1.0f - expf(-1.0f / (0.08f * player_rate));
    bass_hold = 0;
    bass_gain = 0;
    low[0] = low[1] = 0;
    filter_block(dma[0]);
    pending = decode_frame();
    if (pending < 0) goto failed;
    if (pending) filter_block(dma[1]);
    else memset(dma[1], 0, samples*sizeof(short));
    slot_has_audio[0] = 1;
    slot_has_audio[1] = pending != 0;
    WM8978_I2S_Cfg(2, 0);
    I2S2_Init(I2S_Standard_Phillips, I2S_Mode_MasterTx, I2S_CPOL_Low,
              I2S_DataFormat_16bextended);
    if (I2S2_SampleRate_Set(player_rate)) goto failed;
    i2s_tx_callback = dma_complete;
    I2S2_TX_DMA_Init((u8 *)dma[0], (u8 *)dma[1], samples);
    pending = decode_frame();
    if (pending < 0) goto failed;
    if (paused) {
        memset(dma[0], 0, samples * sizeof(short));
        memset(dma[1], 0, samples * sizeof(short));
        slot_has_audio[0] = slot_has_audio[1] = 0;
        player_paused = 1;
    }
    player_failed = 0;
    player_active = 1;
    I2S_Play_Start();
    return 1;
failed:
    player_stop();
    return 0;
}

int player_open(const TCHAR *path)
{
    return player_open_at(path, 0, 0);
}

static int commit(unsigned period, const short *pcm)
{
    unsigned inactive;
    int ok = 0;
    taskENTER_CRITICAL();
    inactive = (DMA2_Stream5->CR & DMA_SxCR_CT) ? 0 : 1;
    /* DMA continues in the critical section. Leave time for the SRAM copy. */
    if (period == player_period && DMA2_Stream5->NDTR >= 64 &&
        DMA_GetFlagStatus(DMA2_Stream5, DMA_FLAG_TCIF5) == RESET) {
        if (pcm) memcpy(dma[inactive], pcm, samples * sizeof(short));
        else memset(dma[inactive], 0, samples * sizeof(short));
        slot_has_audio[inactive] = pcm != NULL;
        ok = 1;
    }
    taskEXIT_CRITICAL();
    if (!ok) player_underruns++;
    return ok;
}

void player_pump(void)
{
    unsigned period = player_period;
    if (!player_active || period == served) return;
    if (period - served > 1) player_underruns += period - served - 1;
    served = period;
    player_seconds = player_milliseconds() / 1000;
    if (pending < 0) {
        player_failed = 1;
        player_stop();
    } else if (player_paused || !pending) {
        if (commit(period, NULL) && !player_paused && ++drained == 2) {
            player_stop();
            player_finished = 1;
        }
    } else {
        filter_block(processed);
        if (!commit(period, processed)) return;
        spectrum_feed(processed, samples, player_rate);
        pending = decode_frame();
    }
}
