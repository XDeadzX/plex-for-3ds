/**
 * sw_decode.c - Software H.264 decoding with FFmpeg's h264 decoder
 *
 * The original 3DS has no hardware video decoder, so video is decoded on
 * the CPU. That is slow (ARM11), so playback asks Plex for small frames
 * (144p/240p), turns off the deblocking filter on non-reference frames,
 * and drops non-reference frames entirely while the picture runs late.
 */

#include <3ds.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>

#include "video/sw_decode.h"
#include "util/log.h"

#define ALIGN16(x) (((x) + 15) & ~15)

/* ── YUV 4:2:0 -> RGB565 (BT.601, limited range) ───────────────────── */

static uint8_t s_clamp[1024];        /* index + 384 -> 0..255 */
static int16_t s_y[256], s_rv[256], s_gu[256], s_gv[256], s_bu[256];
static bool s_tables;

static void build_tables(void)
{
    for (int i = 0; i < 1024; i++) {
        int v = i - 384;
        s_clamp[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    for (int i = 0; i < 256; i++) {
        s_y[i]  = (int16_t)((298 * (i - 16) + 128) >> 8);
        s_rv[i] = (int16_t)((409 * (i - 128)) >> 8);
        s_gu[i] = (int16_t)((100 * (i - 128)) >> 8);
        s_gv[i] = (int16_t)((208 * (i - 128)) >> 8);
        s_bu[i] = (int16_t)((516 * (i - 128)) >> 8);
    }
    s_tables = true;
}

static inline uint16_t px565(int y, int r_off, int g_off, int b_off)
{
    const uint8_t *cl = s_clamp + 384;
    int r = cl[y + r_off], g = cl[y - g_off], b = cl[y + b_off];
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static void yuv420_to_rgb565(const AVFrame *f, uint8_t *dst, int dst_w, int w, int h)
{
    for (int y = 0; y + 1 < h; y += 2) {
        const uint8_t *y0 = f->data[0] + y * f->linesize[0];
        const uint8_t *y1 = y0 + f->linesize[0];
        const uint8_t *u  = f->data[1] + (y / 2) * f->linesize[1];
        const uint8_t *v  = f->data[2] + (y / 2) * f->linesize[2];
        uint16_t *d0 = (uint16_t *)dst + y * dst_w;
        uint16_t *d1 = d0 + dst_w;
        for (int x = 0; x + 1 < w; x += 2) {
            int uu = u[x / 2], vv = v[x / 2];
            int ro = s_rv[vv], go = s_gu[uu] + s_gv[vv], bo = s_bu[uu];
            d0[x]     = px565(s_y[y0[x]],     ro, go, bo);
            d0[x + 1] = px565(s_y[y0[x + 1]], ro, go, bo);
            d1[x]     = px565(s_y[y1[x]],     ro, go, bo);
            d1[x + 1] = px565(s_y[y1[x + 1]], ro, go, bo);
        }
    }
}

/* ── Hardware colour conversion (Y2R) ───────────────────────────────
 * Every 3DS has a YUV->RGB converter. It reads the three planes straight
 * from the decoder's frame and writes RGB565 already in the GPU's 8x8
 * tile order, so both the CPU conversion and the CPU tiling go away.
 * The first frame is converted both ways and compared; if the hardware
 * result doesn't match, the CPU path is used for the rest of the session. */

static bool s_y2r_init;
static Handle s_y2r_event;

static bool y2r_open(void)
{
    if (s_y2r_init) return true;
    if (R_FAILED(y2rInit())) { log_write("Y2R: init failed"); return false; }
    Y2RU_SetTransferEndInterrupt(true);
    if (R_FAILED(Y2RU_GetTransferEndEvent(&s_y2r_event))) {
        y2rExit();
        log_write("Y2R: no transfer event");
        return false;
    }
    s_y2r_init = true;
    return true;
}

/* Convert w x h (multiples of 8) into dst laid out as tiles of a
 * tex_w-wide texture. */
static bool y2r_convert(const AVFrame *f, uint8_t *dst, int tex_w, int w, int h)
{
    bool busy = false;
    Y2RU_IsBusyConversion(&busy);
    if (busy) Y2RU_StopConversion();

    Y2RU_ConversionParams p = {
        .input_format = INPUT_YUV420_INDIV_8,
        .output_format = OUTPUT_RGB_16_565,
        .rotation = ROTATION_NONE,
        .block_alignment = BLOCK_8_BY_8,
        .input_line_width = (s16)w,
        .input_lines = (s16)h,
        .standard_coefficient = COEFFICIENT_ITU_R_BT_601,
        .unused = 0,
        .alpha = 0xFF,
    };
    if (R_FAILED(Y2RU_SetConversionParams(&p))) return false;

    int ls0 = f->linesize[0], ls1 = f->linesize[1], ls2 = f->linesize[2];
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)f->data[0], ls0 * h);
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)f->data[1], ls1 * h / 2);
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32)f->data[2], ls2 * h / 2);

    Y2RU_SetSendingY(f->data[0], w * h, w, ls0 - w);
    Y2RU_SetSendingU(f->data[1], w * h / 4, w / 2, ls1 - w / 2);
    Y2RU_SetSendingV(f->data[2], w * h / 4, w / 2, ls2 - w / 2);
    /* One row of tiles is w*8 pixels; skip to the next texture tile row */
    Y2RU_SetReceiving(dst, w * h * 2, w * 8 * 2, (tex_w - w) * 8 * 2);

    svcClearEvent(s_y2r_event);
    if (R_FAILED(Y2RU_StartConversion())) return false;
    if (svcWaitSynchronization(s_y2r_event, 200000000LL) != 0) {
        Y2RU_StopConversion();
        return false;
    }
    svcInvalidateProcessDataCache(CUR_PROCESS_HANDLE, (u32)dst, tex_w * h * 2);
    return true;
}

/* Pixel (x, y) offset (in pixels) inside a tiled texture tex_w wide */
static inline int tiled_off(int x, int y, int tex_w)
{
    int m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) |
            ((x & 4) << 2) | ((y & 4) << 3);
    return ((y >> 3) * (tex_w >> 3) + (x >> 3)) * 64 + m;
}

/* Compare the hardware result with the CPU conversion of the same frame */
static bool y2r_matches(const uint16_t *tiled, const uint16_t *lin, int lin_w,
                        int tex_w, int w, int h)
{
    int good = 0, total = 0;
    for (int y = 3; y < h; y += 13) {
        for (int x = 5; x < w; x += 17) {
            uint16_t a = tiled[tiled_off(x, y, tex_w)], b = lin[y * lin_w + x];
            int dr = abs((a >> 11) - (b >> 11));
            int dg = abs(((a >> 5) & 63) - ((b >> 5) & 63));
            int db = abs((a & 31) - (b & 31));
            if (dr <= 3 && dg <= 6 && db <= 3) good++;
            total++;
        }
    }
    log_write("Y2R: self-check %d/%d pixels match", good, total);
    return total > 0 && good * 10 >= total * 9;
}

/* ── Zeroed allocations for FFmpeg ─────────────────────────────────
 * The first video always decoded fine and every later one failed with
 * AVERROR_INVALIDDATA a few frames in. The only thing that differs is
 * that later sessions get recycled (non-zero) heap memory, so something
 * in this FFmpeg build reads memory it never set. The Makefile links with
 * -Wl,--wrap=av_malloc so FFmpeg's av_malloc() calls land here and always
 * get zeroed memory, like the first session did. */
void *__wrap_av_malloc(size_t size)
{
    return av_mallocz(size);
}

/* ── Decoder ───────────────────────────────────────────────────────── */

bool sw_init(sw_ctx_t *c, const void *codecpar, double time_base, int width, int height)
{
    memset(c, 0, sizeof(*c));
    if (!s_tables) build_tables();

    const AVCodecParameters *par = (const AVCodecParameters *)codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec) { log_write("SW: no decoder for codec %d", par->codec_id); return false; }

    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;
    avcodec_parameters_to_context(ctx, par);
    ctx->thread_count = 1;                     /* the app only gets one core on Old 3DS */
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;        /* allow non-spec-exact speedups */
    ctx->skip_loop_filter = AVDISCARD_NONREF;  /* no deblocking on B-frames */
    if (avcodec_open2(ctx, codec, NULL) < 0) {
        log_write("SW: avcodec_open2 failed");
        avcodec_free_context(&ctx);
        return false;
    }

    c->codec_ctx = ctx;
    c->frame = av_frame_alloc();
    c->time_base = time_base;
    c->last_pts = -1.0;
    ctx->pkt_timebase = av_d2q(time_base, 1 << 30);
    c->width = width;
    c->height = height;
    c->buf_w = ALIGN16(width);
    c->buf_h = ALIGN16(height);
    c->tex_w = c->buf_w > 512 ? 1024 : 512;    /* same rule as the video texture */
    c->rgb = linearAlloc(c->tex_w * c->buf_h * 2);
    if (!c->frame || !c->rgb) { sw_cleanup(c); return false; }
    memset(c->rgb, 0, c->tex_w * c->buf_h * 2);
    c->y2r_state = y2r_open() ? 0 : -1;
    log_write("SW: software H.264 decoder ready, %dx%d", width, height);
    return true;
}

void sw_set_skip_level(sw_ctx_t *c, int level)
{
    AVCodecContext *ctx = c->codec_ctx;
    if (!ctx || level == c->skip_level) return;
    c->skip_level = level;
    c->skipping = level > 0;
    ctx->skip_frame = level > 0 ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
    ctx->skip_loop_filter = level > 1 ? AVDISCARD_ALL : AVDISCARD_NONREF;
}

void sw_decode_packet(sw_ctx_t *c, const void *pkt, void (*on_frame)(double pts))
{
    AVCodecContext *ctx = c->codec_ctx;
    AVFrame *f = c->frame;
    if (!ctx) return;
    u64 t0 = svcGetSystemTick();
    int sr = avcodec_send_packet(ctx, (const AVPacket *)pkt);
    if (sr < 0) {
        if (++c->dropped <= 5 || c->dropped % 100 == 0)
            log_write("SW: decode error %d (#%d)", sr, c->dropped);
        return;
    }
    while (avcodec_receive_frame(ctx, f) >= 0) {
        u64 t1 = svcGetSystemTick();
        c->dec_us_total += (uint32_t)((t1 - t0) / (SYSCLOCK_ARM11 / 1000000));
        if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
            int w = f->width < c->width ? f->width : c->width;
            int h = f->height < c->height ? f->height : c->height;
            /* Hardware converter wants multiples of 8; frame planes are
             * padded, so rounding the width up reads padding only */
            int w8 = (w + 7) & ~7, h8 = (h + 7) & ~7;
            /* Rounding the height up reads the decoder's padding rows,
             * which exist when the coded height covers them; otherwise
             * round down (leaves up to 7 rows unconverted). */
            if (h8 > ctx->coded_height) h8 = h & ~7;
            if (w8 > f->linesize[0] || w8 > c->buf_w) w8 = w & ~7;
            c->rgb_tiled = false;
            if (c->y2r_state >= 0 && f->format == AV_PIX_FMT_YUV420P && w8 >= 64 && h8 >= 8) {
                if (c->y2r_state == 0) {
                    /* Self-check: CPU result into the top of the buffer's
                     * linear scratch, hardware result after it */
                    uint16_t *lin = malloc(c->buf_w * c->buf_h * 2);
                    bool ok = lin && y2r_convert(f, c->rgb, c->tex_w, w8, h8);
                    if (ok) {
                        yuv420_to_rgb565(f, (uint8_t *)lin, c->buf_w, w, h);
                        ok = y2r_matches((uint16_t *)c->rgb, lin, c->buf_w, c->tex_w, w8, h8);
                    }
                    free(lin);
                    c->y2r_state = ok ? 1 : -1;
                    log_write("Y2R: %s", ok ? "hardware colour conversion on"
                                            : "doesn't match, using the CPU");
                    if (ok) { c->rgb_tiled = true; c->tiled_rows = h8; }
                } else if (y2r_convert(f, c->rgb, c->tex_w, w8, h8)) {
                    c->rgb_tiled = true;
                    c->tiled_rows = h8;
                } else {
                    log_write("Y2R: conversion failed, using the CPU");
                    c->y2r_state = -1;
                }
            }
            if (!c->rgb_tiled)
                yuv420_to_rgb565(f, c->rgb, c->buf_w, w, h);
            c->conv_us_total += (uint32_t)((svcGetSystemTick() - t1) / (SYSCLOCK_ARM11 / 1000000));
            int64_t ts = f->pts;
            if (ts == AV_NOPTS_VALUE) ts = f->best_effort_timestamp;
            if (ts == AV_NOPTS_VALUE) ts = f->pkt_dts;
            double pts;
            if (ts != AV_NOPTS_VALUE) {
                pts = ts * c->time_base;
            } else if (c->last_pts >= 0.0) {
                /* No timestamp at all: assume the next frame at the
                 * stream's frame rate (24000/1001 if unknown) */
                double fps = (ctx->framerate.num > 0 && ctx->framerate.den > 0)
                           ? (double)ctx->framerate.num / ctx->framerate.den : 23.976;
                pts = c->last_pts + 1.0 / fps;
            } else {
                pts = 0.0;
            }
            if (c->frames < 3)
                log_write("SW: frame %d pts=%.3f (pts=%lld be=%lld dts=%lld)", c->frames, pts,
                          (long long)f->pts, (long long)f->best_effort_timestamp,
                          (long long)f->pkt_dts);
            c->last_pts = pts;
            c->frames++;
            on_frame(pts);
        } else {
            static bool warned;
            if (!warned) { log_write("SW: unsupported pixel format %d", f->format); warned = true; }
        }
        av_frame_unref(f);
        t0 = svcGetSystemTick();
    }
    c->dec_us_total += (uint32_t)((svcGetSystemTick() - t0) / (SYSCLOCK_ARM11 / 1000000));
}

void sw_cleanup(sw_ctx_t *c)
{
    if (c->codec_ctx) {
        AVCodecContext *ctx = c->codec_ctx;
        avcodec_free_context(&ctx);
    }
    if (c->frame) {
        AVFrame *f = c->frame;
        av_frame_free(&f);
    }
    if (c->rgb) linearFree(c->rgb);
    memset(c, 0, sizeof(*c));
}
