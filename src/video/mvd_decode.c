/**
 * mvd_decode.c — MVD hardware H.264 decoder (New 3DS only)
 *
 * Feeds AVCC-format H.264 packets from FFmpeg's demuxer to the
 * MVD hardware decoder after converting to Annex B format.
 *
 * Reference: Video_player_for_3DS/source/system/util/decoder.c
 * Reference: ThirdTube/source/network_decoder/network_decoder.cpp
 */

#include <3ds.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include "video/mvd_decode.h"
#include "util/log.h"

#define ALIGN16(x) (((x) + 15) & ~15)
#define NAL_BUF_SIZE (256 * 1024)  /* 256KB for NAL unit conversion */

/* ── Availability check ────────────────────────────────────────────── */

static volatile int s_probe_done;
static Result s_probe_ret;

static void mvd_probe_thread(void *arg)
{
    (void)arg;
    Result ret = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264,
                            MVD_OUTPUT_BGR565, MVD_DEFAULT_WORKBUF_SIZE, NULL);
    if (R_SUCCEEDED(ret)) mvdstdExit();
    s_probe_ret = ret;
    __atomic_store_n(&s_probe_done, 1, __ATOMIC_RELEASE);
}

bool mvd_is_available(void)
{
    /* Checked once and cached. Asking srv for a service that doesn't exist
     * can block forever (Old 3DS, or emulators such as Azahar that don't
     * provide mvd:STD), which froze the app on "play". So check the model
     * and that the service is registered before touching it. */
    static int s_cached = -1;
    if (s_cached >= 0) return s_cached == 1;

    bool is_new = false;
    if (R_FAILED(APT_CheckNew3DS(&is_new)) || !is_new) {
        log_write("MVD: not a New 3DS, hardware decoder unavailable");
        s_cached = 0;
        return false;
    }
    log_write("MVD: New 3DS, checking for the decoder service");
    bool registered = false;
    Result r = srvIsServiceRegistered(&registered, "mvd:STD");
    if (R_FAILED(r) || !registered) {
        log_write("MVD: mvd:STD service not available (r=0x%08lX)", (unsigned long)r);
        s_cached = 0;
        return false;
    }
    /* Emulators in New 3DS mode list the service but may never answer
     * (Azahar: black screen at startup). Probe on a helper thread and give
     * up after 2 seconds; a stuck helper is simply left behind. */
    log_write("MVD: probing hardware decoder");
    s_probe_done = 0;
    Thread t = threadCreate(mvd_probe_thread, NULL, 16 * 1024, 0x30, -1, true);
    if (!t) { s_cached = 0; return false; }
    for (int i = 0; i < 200 && !__atomic_load_n(&s_probe_done, __ATOMIC_ACQUIRE); i++)
        svcSleepThread(10000000LL);
    if (!__atomic_load_n(&s_probe_done, __ATOMIC_ACQUIRE)) {
        log_write("MVD: no answer from the hardware decoder (emulator?), using software");
        s_cached = 0;
        return false;
    }
    if (R_SUCCEEDED(s_probe_ret)) {
        s_cached = 1;
        log_write("MVD: hardware decoder available");
        return true;
    }
    log_write("MVD: mvdstdInit failed 0x%08lX", (unsigned long)s_probe_ret);
    s_cached = 0;
    return false;
}

/* ── Init / Cleanup ────────────────────────────────────────────────── */

bool mvd_init(mvd_ctx_t *ctx, int width, int height)
{
    memset(ctx, 0, sizeof(*ctx));

    ctx->width = ALIGN16(width);
    ctx->height = ALIGN16(height);

    /* Initialize MVD service */
    Result ret = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264,
                            MVD_OUTPUT_BGR565, MVD_DEFAULT_WORKBUF_SIZE, NULL);
    if (R_FAILED(ret))
        return false;

    /* Allocate NAL buffer in linear memory (required by MVD DMA) */
    ctx->nal_buf = linearAlloc(NAL_BUF_SIZE);
    if (!ctx->nal_buf) {
        mvdstdExit();
        return false;
    }
    ctx->nal_buf_size = NAL_BUF_SIZE;

    /* Allocate double-buffered output frames in linear memory */
    int frame_size = ctx->width * ctx->height * 2; /* BGR565 = 2 bytes/pixel */
    for (int i = 0; i < 2; i++) {
        ctx->frame_buf[i] = linearAlloc(frame_size);
        if (!ctx->frame_buf[i]) {
            mvd_cleanup(ctx);
            return false;
        }
        memset(ctx->frame_buf[i], 0, frame_size);
    }

    ctx->frame_write_idx = 0;
    ctx->initialized = true;
    return true;
}

void mvd_cleanup(mvd_ctx_t *ctx)
{
    if (ctx->initialized)
        mvdstdExit();

    if (ctx->nal_buf) {
        linearFree(ctx->nal_buf);
        ctx->nal_buf = NULL;
    }
    for (int i = 0; i < 2; i++) {
        if (ctx->frame_buf[i]) {
            linearFree(ctx->frame_buf[i]);
            ctx->frame_buf[i] = NULL;
        }
    }
    ctx->initialized = false;
}

/* ── SPS/PPS extraction from AVCC extradata ────────────────────────── */

bool mvd_send_sps_pps(mvd_ctx_t *ctx, const uint8_t *extradata, int extradata_size)
{
    if (!extradata || extradata_size < 8)
        return false;

    /* AVCC extradata layout:
     * [0]    version
     * [1-3]  profile, compat, level
     * [4]    length_size_minus_one (lower 2 bits)
     * [5]    num_sps (lower 5 bits)
     * [6-7]  sps_length (big-endian)
     * [8..]  sps_data
     * [..]   num_pps
     * [..]   pps_length
     * [..]   pps_data
     */

    int offset = 6;
    int sps_len = (extradata[offset] << 8) | extradata[offset + 1];
    offset += 2;

    if (offset + sps_len > extradata_size)
        return false;

    /* Send SPS with Annex B start code */
    int pos = 0;
    ctx->nal_buf[pos++] = 0x00;
    ctx->nal_buf[pos++] = 0x00;
    ctx->nal_buf[pos++] = 0x01;
    memcpy(ctx->nal_buf + pos, extradata + offset, sps_len);
    pos += sps_len;

    GSPGPU_FlushDataCache(ctx->nal_buf, pos);
    mvdstdProcessVideoFrame(ctx->nal_buf, pos, 0, NULL);

    offset += sps_len;

    /* PPS count byte */
    if (offset >= extradata_size) return false;
    offset++; /* skip num_pps */

    if (offset + 2 > extradata_size) return false;
    int pps_len = (extradata[offset] << 8) | extradata[offset + 1];
    offset += 2;

    if (offset + pps_len > extradata_size)
        return false;

    /* Send PPS with Annex B start code */
    pos = 0;
    ctx->nal_buf[pos++] = 0x00;
    ctx->nal_buf[pos++] = 0x00;
    ctx->nal_buf[pos++] = 0x01;
    memcpy(ctx->nal_buf + pos, extradata + offset, pps_len);
    pos += pps_len;

    GSPGPU_FlushDataCache(ctx->nal_buf, pos);
    mvdstdProcessVideoFrame(ctx->nal_buf, pos, 0, NULL);

    ctx->sps_sent = true;
    return true;
}

/* ── Decode a video packet ─────────────────────────────────────────── */


/* ── Output detection (sentinel pixels) ───────────────────────────── */

#define MVD_SENTINEL 0x1111u

static void mvd_sentinel_offsets(const mvd_ctx_t *ctx, int off[5])
{
    int w = ctx->width, h = ctx->height;
    off[0] = 0;                              /* top-left */
    off[1] = w - 1;                          /* top-right */
    off[2] = (h - 1) * w;                    /* bottom-left */
    off[3] = h * w - 1;                      /* bottom-right */
    off[4] = (h / 2) * w + w / 2;            /* centre, always real picture */
}

static void mvd_mark(mvd_ctx_t *ctx)
{
    uint16_t *px = (uint16_t *)ctx->frame_buf[ctx->frame_write_idx];
    int off[5];
    mvd_sentinel_offsets(ctx, off);
    for (int i = 0; i < 5; i++) px[off[i]] = MVD_SENTINEL;
    /* Write back and drop the cached lines so the CPU sees what the
     * MVD DMA writes next, not our own stale copy. */
    GSPGPU_FlushDataCache(px, ctx->width * ctx->height * 2);
    GSPGPU_InvalidateDataCache(px, ctx->width * ctx->height * 2);
}

static bool mvd_written(mvd_ctx_t *ctx)
{
    uint16_t *px = (uint16_t *)ctx->frame_buf[ctx->frame_write_idx];
    int off[5];
    mvd_sentinel_offsets(ctx, off);
    GSPGPU_InvalidateDataCache(px, ctx->width * ctx->height * 2);
    for (int i = 0; i < 5; i++)
        if (px[off[i]] != MVD_SENTINEL) return true;
    return false;
}

static void mvd_commit(mvd_ctx_t *ctx)
{
    ctx->frame_write_idx ^= 1; /* this buffer is now the finished frame */
    ctx->frame_ready = true;
}

static void mvd_config(mvd_ctx_t *ctx, MVDSTD_Config *config)
{
    mvdstdGenerateDefaultConfig(config, ctx->width, ctx->height,
                                ctx->width, ctx->height, NULL, NULL, NULL);
    config->physaddr_outdata0 = osConvertVirtToPhys(ctx->frame_buf[ctx->frame_write_idx]);
}

/* Find the next Annex B start code at or after i; returns its offset or size */
static int next_start(const uint8_t *d, int size, int i)
{
    for (; i + 3 <= size; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) return i;
    return size;
}

/*
 * A keyframe packet carries SPS + PPS + picture in one access unit. Fed
 * whole, MVD answers 0x17004 (parameter sets taken) and the picture in
 * the same buffer was lost: every P-frame up to the next keyframe then
 * decoded against nothing (smeared, blocky start, 2026-11-28). So the
 * parameter sets go in as calls of their own, then the rest of the
 * access unit (without them and without the access unit delimiter).
 * Returns the number of bytes left in nal_buf to feed as the picture.
 */
static int annexb_prepare(mvd_ctx_t *ctx, const uint8_t *data, int size)
{
    bool has_ps = false;
    for (int i = next_start(data, size, 0); i < size; ) {
        int p = i + 3;
        int t = p < size ? (data[p] & 0x1F) : 0;
        if (t == 7 || t == 8) { has_ps = true; break; }
        i = next_start(data, size, p);
    }
    if (!has_ps) {
        memcpy(ctx->nal_buf, data, size);
        return size;
    }

    int out = 0;
    for (int i = next_start(data, size, 0); i < size; ) {
        int p = i + 3;                      /* NAL header */
        int end = next_start(data, size, p);
        int nal_end = end;
        /* a 4-byte start code's leading zero belongs to the next NAL */
        while (nal_end > p && data[nal_end - 1] == 0 && end < size) nal_end--;
        int t = p < size ? (data[p] & 0x1F) : 0;
        int len = nal_end - p;
        if (len > 0 && (t == 7 || t == 8)) {
            if (3 + len <= ctx->nal_buf_size) {
                ctx->nal_buf[0] = 0; ctx->nal_buf[1] = 0; ctx->nal_buf[2] = 1;
                memcpy(ctx->nal_buf + 3, data + p, len);
                MVDSTD_Config config;
                mvd_config(ctx, &config);
                MVDSTD_SetConfig(&config);
                GSPGPU_FlushDataCache(ctx->nal_buf, 3 + len);
                mvdstdProcessVideoFrame(ctx->nal_buf, 3 + len, 0, NULL);
            }
        }
        i = end;
    }
    /* Then the picture: everything except parameter sets and delimiters */
    for (int i = next_start(data, size, 0); i < size; ) {
        int p = i + 3;
        int end = next_start(data, size, p);
        int nal_end = end;
        while (nal_end > p && data[nal_end - 1] == 0 && end < size) nal_end--;
        int t = p < size ? (data[p] & 0x1F) : 0;
        int len = nal_end - p;
        if (len > 0 && t != 7 && t != 8 && t != 9 && out + 3 + len <= ctx->nal_buf_size) {
            ctx->nal_buf[out++] = 0; ctx->nal_buf[out++] = 0; ctx->nal_buf[out++] = 1;
            memcpy(ctx->nal_buf + out, data + p, len);
            out += len;
        }
        i = end;
    }
    static int logged;
    if (logged++ < 3)
        log_write("MVD: keyframe split, parameter sets fed first, %d bytes of picture", out);
    return out;
}

bool mvd_decode_packet(mvd_ctx_t *ctx, const uint8_t *data, int size)
{
    if (!ctx->initialized)
        return false;

    /* Detect packet format:
     * - TS demuxer: already Annex B (starts with 00 00 00 01 or 00 00 01)
     * - MP4 demuxer: AVCC format (4-byte big-endian length prefix)
     * Check by looking for Annex B start code at the beginning. */
    bool is_annexb = (size >= 4 &&
                      data[0] == 0x00 && data[1] == 0x00 &&
                      (data[2] == 0x01 || (data[2] == 0x00 && data[3] == 0x01)));

    int dst_off = 0;

    if (is_annexb) {
        /* Already Annex B — copy directly to linear memory buffer.
         * SPS/PPS are inline in the stream, MVD handles them automatically. */
        if (size > ctx->nal_buf_size)
            size = ctx->nal_buf_size;
        dst_off = annexb_prepare(ctx, data, size);
    } else {
        /* AVCC format — convert to Annex B */
        int src_off = 0;
        while (src_off + 4 < size && dst_off + 3 < ctx->nal_buf_size) {
            uint32_t nal_size = ((uint32_t)data[src_off] << 24) |
                                ((uint32_t)data[src_off + 1] << 16) |
                                ((uint32_t)data[src_off + 2] << 8) |
                                (uint32_t)data[src_off + 3];
            src_off += 4;

            if ((int)(src_off + nal_size) > size)
                break;
            if ((int)(dst_off + 3 + nal_size) > ctx->nal_buf_size)
                break;

            ctx->nal_buf[dst_off++] = 0x00;
            ctx->nal_buf[dst_off++] = 0x00;
            ctx->nal_buf[dst_off++] = 0x01;

            memcpy(ctx->nal_buf + dst_off, data + src_off, nal_size);
            dst_off += nal_size;
            src_off += nal_size;
        }
    }

    if (dst_off == 0)
        return false;

    /* Sanity check: reject obviously corrupt NAL data before feeding MVD.
     * MVD operates via DMA — corrupt input can crash the entire system. */
    if (dst_off < 5) {
        log_write("MVD: NAL too small (%d bytes), skipping", dst_off);
        return false;
    }

    /* Mark the write buffer so we can tell whether MVD really wrote a new
     * picture. With B-frames, MVD holds pictures back to output them in
     * display order: some NALs give no picture and some give two. The
     * return codes don't say which, so (like Video player for 3DS) we
     * watch sentinel pixels instead of trusting "render OK". v0.1.8 and
     * earlier pushed the buffer on every NAL, which showed stale pictures
     * (replays) and dropped held-back ones (skips). */
    mvd_mark(ctx);

    MVDSTD_Config config;
    mvd_config(ctx, &config);
    MVDSTD_SetConfig(&config);

    /* Flush cache and feed NAL to MVD */
    GSPGPU_FlushDataCache(ctx->nal_buf, dst_off);
    Result ret = mvdstdProcessVideoFrame(ctx->nal_buf, dst_off, 0, NULL);

    static int frame_count = 0;
    frame_count++;
    if (frame_count <= 5 || frame_count % 100 == 0) {
        log_write("MVD: ProcessNAL ret=0x%08lX nal_size=%d frame#%d",
                  (unsigned long)ret, dst_off, frame_count);
    }

    if (R_FAILED(ret) && !MVD_CHECKNALUPROC_SUCCESS(ret)) {
        log_write("MVD: ProcessNAL FAILED ret=0x%08lX", (unsigned long)ret);
        return false;
    }

    /* Plex puts SPS/PPS in the same packet as each keyframe, so a
     * "parameter set" status can still come with a picture to render:
     * always ask, the sentinel check tells us if one came out. */
    static int n_param;
    if (ret == MVD_STATUS_PARAMSET && (++n_param <= 3 || n_param % 50 == 0))
        log_write("MVD: param-set status #%d", n_param);

    /* Some firmware writes the picture during ProcessVideoFrame itself */
    if (mvd_written(ctx)) { mvd_commit(ctx); return true; }

    return mvd_render_more(ctx);
}

bool mvd_render_more(mvd_ctx_t *ctx)
{
    if (!ctx->initialized) return false;
    mvd_mark(ctx);
    MVDSTD_Config config;
    mvd_config(ctx, &config);
    Result ret = mvdstdRenderVideoFrame(&config, true);
    if (mvd_written(ctx)) { mvd_commit(ctx); return true; }
    (void)ret;
    return false;
}

uint8_t *mvd_get_frame(mvd_ctx_t *ctx)
{
    /* Return the last completed frame (not the one being written to) */
    return ctx->frame_buf[ctx->frame_write_idx ^ 1];
}

void mvd_get_dimensions(const mvd_ctx_t *ctx, int *width, int *height)
{
    if (width) *width = ctx->width;
    if (height) *height = ctx->height;
}
