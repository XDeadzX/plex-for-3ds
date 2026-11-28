/**
 * video_player.c — Video streaming player orchestrator
 *
 * Coordinates: network download → FFmpeg demux → MVD decode → display
 *              + FFmpeg AAC decode → swr_convert → NDSP audio
 *
 * Threading: network thread fills ring buffer, decode thread demuxes
 * and feeds both MVD (video) and NDSP (audio), main thread renders.
 */

#include <3ds.h>
#include <citro2d.h>
#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include <malloc.h>

/* Memory report for the log (libctru calls only). Old 3DS has far less. */
void video_player_log_memory(const char *when)
{
    struct mallinfo mi = mallinfo();
    /* uordblks came out as nonsense (~3.9 GB) once; derive it instead */
    long arena = (long)(unsigned)mi.arena, freeb = (long)(unsigned)mi.fordblks;
    long used = arena - freeb;
    if (used < 0 || used > arena) used = 0;
    log_write("MEM %s: heap in use %ld KB (arena %ld KB), linear free %lu KB", when,
              used / 1024, arena / 1024,
              (unsigned long)(linearSpaceFree() / 1024));
}
#include <curl/curl.h>
#include <sys/socket.h>
#include "api/plex.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>

#include "video/video_player.h"
#include "video/ffmpeg_demux.h"
#include "video/mvd_decode.h"
#include "video/sw_decode.h"

/* ── Ring buffer for network data ──────────────────────────────────── */

#define RING_SIZE       (512 * 1024)  /* 512KB */
#define PREFETCH_BYTES  (32 * 1024)   /* 32KB before starting decode */
#define AUDIO_BUF_SIZE  4096          /* PCM samples per NDSP buffer */
#define NUM_AUDIO_BUFS  4

/* ── Video frame queue (decode → convert thread) ───────────────────── */

#define FRAME_QUEUE_SIZE 6  /* more headroom between decode and convert */

typedef struct {
    u8     *data;          /* BGR565 pixel data (allocated once) */
    double  pts;           /* presentation timestamp (seconds) */
    int     width, height; /* frame dimensions */
    bool    valid;
    bool    tiled;         /* data is already in GPU tile order (Y2R) */
    int     bytes;         /* bytes of tiled data */
} queued_frame_t;

typedef struct {
    queued_frame_t frames[FRAME_QUEUE_SIZE];
    int     alloc_bytes;
    int            write_idx;
    int            read_idx;
    volatile int   count;  /* number of frames available to read */
    LightLock      lock;
} frame_queue_t;

/* ── Player state ──────────────────────────────────────────────────── */

static struct {
    /* Threads: network, decode, convert */
    Thread          net_thread;
    Thread          decode_thread;
    Thread          convert_thread;
    volatile bool   stop_requested;

    /* State */
    video_state_t   state;
    LightLock       state_lock;
    char            error_msg[128];

    /* Stream info */
    char            url[2048];
    int64_t         duration_ticks;
    int64_t         seek_offset_ticks; /* added to stream PTS for correct position after seek */
    double          first_video_pts;   /* first PTS seen; Plex TS output may not start at 0 */
    bool            seen_keyframe;     /* video packets before the first keyframe are dropped */
    double          key_pts;           /* PTS of that keyframe; earlier pictures are dropped */
    /* MVD returns frames in display order, but packets arrive in decode
     * order (B-frames). Keep the PTS of every fed packet sorted and give
     * each output frame the smallest one, as ThirdTube does. */
    double          pts_pending[32];
    int             pts_pending_n;
    volatile int64_t position_ticks;

    /* Demuxer */
    demux_ctx_t     demux;

    /* Video decode */
    mvd_ctx_t       mvd;
    sw_ctx_t        sw;                /* software decoder (no MVD) */
    bool            use_sw;
    double          last_video_pts;
    bool            first_frame;

    /* Audio decode */
    AVCodecContext  *audio_dec_ctx;
    bool            audio_swr_ready;
    SwrContext      *swr_ctx;
    int             audio_sample_rate;

    /* A/V sync — audio is the master clock */
    double          audio_buf_pts[NUM_AUDIO_BUFS];
    volatile bool   audio_playing;

    /* NDSP audio output */
    int             ndsp_channel;
    ndspWaveBuf     wave_bufs[NUM_AUDIO_BUFS];
    s16            *pcm_bufs[NUM_AUDIO_BUFS];
    int             audio_buf_idx;

    /* Frame queue: decode thread → convert thread */
    frame_queue_t   fq;

    /* Frame display: convert thread → main thread */
    C3D_Tex         frame_tex[2];     /* double-buffered textures (left eye / 2D) */
    C2D_Image       frame_img;
    bool            tex_initialized;
    int             tex_write_idx;    /* convert writes to this */
    volatile int    tex_display_idx;  /* main thread displays this */
    volatile bool   new_tex_ready;
    LightLock       tex_lock;

    /* Stereoscopic 3D (SBS) */
    bool            is_3d;             /* mode_3d != VP_3D_NONE */
    vp_3d_mode_t    mode_3d;

    /* Offline cache: url is an sdmc:/ path, played without the network
     * thread or ring buffer (FFmpeg opens the file directly, seekable) */
    bool            is_local;
    C3D_Tex         frame_tex_right[2]; /* right eye double-buffered (3D only) */
    C2D_Image       frame_img_right;

    /* Display dimensions */
    int             display_width;
    int             tex_w;
    int             display_height;

    /* Diagnostics */
    volatile int    frames_decoded;
    volatile int    frames_displayed;
    u64             last_fps_tick;
    float           decode_fps;
    float           display_fps;
} s_vp;

/* Container FFmpeg is told to expect (NULL = probe). See video_player_set_format(). */
static const char *s_container_fmt = "mpegts";

void video_player_set_format(const char *fmt)
{
    s_container_fmt = fmt;
}

/* Morton tiling offset tables — declared early, used by convert thread */
static int s_inc_x[1024];
static int s_inc_y[1024];
static bool s_inc_tables_built = false;
static inline void tile_row_morton(u8 *tex, int dst_row,
                                   const u8 *src, int pixel_w);
static Tex3DS_SubTexture s_subtex;

/* ── PTS reorder (decode order -> display order) ───────────────────── */

static void pts_pending_add(double pts)
{
    int n = s_vp.pts_pending_n;
    if (n >= (int)(sizeof(s_vp.pts_pending) / sizeof(s_vp.pts_pending[0]))) {
        /* Full (decoder output lagging): drop the oldest/smallest */
        memmove(&s_vp.pts_pending[0], &s_vp.pts_pending[1], (n - 1) * sizeof(double));
        n--;
    }
    int i = n;
    while (i > 0 && s_vp.pts_pending[i - 1] > pts) {
        s_vp.pts_pending[i] = s_vp.pts_pending[i - 1];
        i--;
    }
    s_vp.pts_pending[i] = pts;
    s_vp.pts_pending_n = n + 1;
}

/* Most entries that can legitimately wait for their picture: the
 * decoder's reorder depth (1-2 with Plex's B-frames) plus slack. */
#define PTS_PENDING_KEEP 4

static double pts_pending_pop(void)
{
    if (s_vp.pts_pending_n <= 0) return -1.0;
    /* Some packets never produce a picture (the host's stream: about 1 in
     * 18). Their timestamps would pile up here and make every later frame
     * look over a second late, so the convert thread kept dropping frames
     * to "catch up". Anything beyond the reorder depth is such a leftover:
     * drop the oldest ones. */
    if (s_vp.pts_pending_n > PTS_PENDING_KEEP) {
        int drop = s_vp.pts_pending_n - PTS_PENDING_KEEP;
        memmove(&s_vp.pts_pending[0], &s_vp.pts_pending[drop],
                PTS_PENDING_KEEP * sizeof(double));
        s_vp.pts_pending_n = PTS_PENDING_KEEP;
    }
    double pts = s_vp.pts_pending[0];
    s_vp.pts_pending_n--;
    memmove(&s_vp.pts_pending[0], &s_vp.pts_pending[1],
            s_vp.pts_pending_n * sizeof(double));
    return pts;
}

/* One picture came out of MVD (display order): give it the earliest
 * pending PTS and queue it for the convert thread. */
static bool fq_push(frame_queue_t *fq, const u8 *data, int w, int h, double pts, int tiled_bytes);

static double get_audio_clock(void);
static u64 s_play_start_ms;
static bool s_force_sw = false;

/* Software path: a picture is ready in s_vp.sw.rgb (display order). */
static void sw_on_frame(double pts)
{
    /* Open-GOP B-frames shown before the keyframe reference a picture
     * from the previous segment: skip them */
    if (pts >= 0.0 && s_vp.key_pts >= 0.0 && pts < s_vp.key_pts - 0.001) return;
    if (pts >= 0.0) {
        if (s_vp.first_video_pts < 0.0) s_vp.first_video_pts = pts;
        double rel = pts - s_vp.first_video_pts;
        if (rel < 0.0) rel = 0.0;
        s_vp.position_ticks = s_vp.seek_offset_ticks + (int64_t)(rel * 10000000.0);
        s_vp.last_video_pts = pts;
    }
    fq_push(&s_vp.fq, s_vp.sw.rgb, s_vp.sw.buf_w, s_vp.sw.buf_h, pts,
            s_vp.sw.rgb_tiled ? s_vp.sw.tex_w * s_vp.sw.tiled_rows * 2 : 0);
    s_vp.frames_decoded++;
}

static void handle_decoded_frame(void)
{
    double video_pts = pts_pending_pop();
    if (video_pts >= 0.0) {
        /* Plex's transcoder may keep source timestamps or add an MPEG-TS
         * start offset, so measure position from the first PTS we see. */
        if (s_vp.first_video_pts < 0.0)
            s_vp.first_video_pts = video_pts;
        double rel = video_pts - s_vp.first_video_pts;
        if (rel < 0.0) rel = 0.0;
        s_vp.position_ticks = s_vp.seek_offset_ticks + (int64_t)(rel * 10000000.0);
    }

    if (s_vp.first_frame) {
        s_vp.first_frame = false;
        return;
    }
    if (video_pts >= 0.0 && s_vp.key_pts >= 0.0 && video_pts < s_vp.key_pts - 0.001)
        return;
    /* If the queue is full, its oldest frame is dropped. */
    u8 *frame_data = mvd_get_frame(&s_vp.mvd);
    if (frame_data) {
        fq_push(&s_vp.fq, frame_data, s_vp.mvd.width, s_vp.mvd.height, video_pts, 0);
        s_vp.frames_decoded++;
    }
}

/* ── Frame queue operations ────────────────────────────────────────── */

static void fq_init(frame_queue_t *fq, int frame_w, int frame_h)
{
    fq->alloc_bytes = frame_w * frame_h * 2;
    LightLock_Init(&fq->lock);
    fq->write_idx = 0;
    fq->read_idx = 0;
    fq->count = 0;
    int frame_size = frame_w * frame_h * 2; /* BGR565 */
    for (int i = 0; i < FRAME_QUEUE_SIZE; i++) {
        fq->frames[i].data = linearAlloc(frame_size);
        fq->frames[i].valid = false;
    }
}

static void fq_cleanup(frame_queue_t *fq)
{
    for (int i = 0; i < FRAME_QUEUE_SIZE; i++) {
        if (fq->frames[i].data) {
            linearFree(fq->frames[i].data);
            fq->frames[i].data = NULL;
        }
    }
    fq->count = 0;
}

/* Push a decoded frame. If queue is full, drop the oldest. */
static bool fq_push(frame_queue_t *fq, const u8 *data, int w, int h, double pts,
                    int tiled_bytes)
{
    LightLock_Lock(&fq->lock);

    if (fq->count >= FRAME_QUEUE_SIZE) {
        /* Drop oldest frame */
        fq->read_idx = (fq->read_idx + 1) % FRAME_QUEUE_SIZE;
        fq->count--;
    }

    queued_frame_t *f = &fq->frames[fq->write_idx];
    if (f->data) {
        int n = tiled_bytes > 0 ? tiled_bytes : w * h * 2;
        if (n > fq->alloc_bytes) n = fq->alloc_bytes;
        memcpy(f->data, data, n);
        f->tiled = tiled_bytes > 0;
        f->bytes = n;
        f->pts = pts;
        f->width = w;
        f->height = h;
        f->valid = true;
        fq->write_idx = (fq->write_idx + 1) % FRAME_QUEUE_SIZE;
        fq->count++;
    }

    LightLock_Unlock(&fq->lock);
    return true;
}

/* Peek at the next frame's PTS without consuming it. Returns -1 if empty. */
static double fq_peek_pts(frame_queue_t *fq)
{
    LightLock_Lock(&fq->lock);
    double pts = -1.0;
    if (fq->count > 0)
        pts = fq->frames[fq->read_idx].pts;
    LightLock_Unlock(&fq->lock);
    return pts;
}

/* Pop the next frame. Returns NULL if empty. */
static queued_frame_t *fq_pop(frame_queue_t *fq)
{
    LightLock_Lock(&fq->lock);
    if (fq->count <= 0) {
        LightLock_Unlock(&fq->lock);
        return NULL;
    }
    queued_frame_t *f = &fq->frames[fq->read_idx];
    fq->read_idx = (fq->read_idx + 1) % FRAME_QUEUE_SIZE;
    fq->count--;
    LightLock_Unlock(&fq->lock);
    return f;
}

/* ── Audio clock (for A/V sync) ────────────────────────────────────── */

/**
 * Get current audio playback position in seconds.
 * Returns -1.0 if audio is not playing (video should display immediately).
 * Same approach as ThirdTube/FourthTube's Util_speaker_get_current_timestamp.
 */
static double get_audio_clock(void)
{
    if (!s_vp.audio_playing || s_vp.audio_sample_rate <= 0)
        return -1.0;

    /* Find the currently playing buffer */
    for (int i = 0; i < NUM_AUDIO_BUFS; i++) {
        if (s_vp.wave_bufs[i].status == NDSP_WBUF_PLAYING) {
            double sample_offset = (double)ndspChnGetSamplePos(s_vp.ndsp_channel)
                                 / (double)s_vp.audio_sample_rate;
            return s_vp.audio_buf_pts[i] + sample_offset;
        }
    }

    /* No buffer playing — check if any are queued */
    double min_queued = 1e30;
    for (int i = 0; i < NUM_AUDIO_BUFS; i++) {
        if (s_vp.wave_bufs[i].status == NDSP_WBUF_QUEUED) {
            if (s_vp.audio_buf_pts[i] < min_queued)
                min_queued = s_vp.audio_buf_pts[i];
        }
    }
    if (min_queued < 1e29)
        return min_queued;

    return -1.0;
}

/* ── Wall clock (used when there is no audio to sync to) ───────────── */

static u64    s_wall_origin_ms;    /* osGetTime() at which pts 0 would play */
static u64    s_wall_pause_ms;     /* when the current pause started, 0 = not paused */
static bool   s_wall_started;

static void wall_clock_reset(void)
{
    s_wall_started = false;
    s_wall_pause_ms = 0;
}

static void wall_clock_pause(bool paused)
{
    u64 now = osGetTime();
    if (paused) {
        if (!s_wall_pause_ms) s_wall_pause_ms = now;
    } else if (s_wall_pause_ms) {
        if (s_wall_started) s_wall_origin_ms += now - s_wall_pause_ms;
        s_wall_pause_ms = 0;
    }
}

/* Master clock: the audio clock when audio is decoding, otherwise wall
 * time anchored to the first frame shown (paused time excluded). */
static double get_master_clock(double first_pts)
{
    if (s_vp.audio_dec_ctx)
        return get_audio_clock();
    if (!s_wall_started) {
        if (first_pts < 0) return -1.0;
        s_wall_origin_ms = osGetTime() - (u64)(first_pts * 1000.0);
        s_wall_started = true;
    }
    u64 now = s_wall_pause_ms ? s_wall_pause_ms : osGetTime();
    return (double)(s64)(now - s_wall_origin_ms) / 1000.0;
}

/* ── Network thread ────────────────────────────────────────────────── */

static int64_t s_net_bytes_rx; /* net thread only — gates retry safety */

/* 0.2.10 asked for a 256 KB TCP receive window here. The 3DS accepted it,
 * downloads were no faster, and the console hung and powered off shortly
 * into playback (sockets share one 1 MB buffer). Don't do that again. */

static size_t net_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    demux_ctx_t *demux = (demux_ctx_t *)userdata;
    size_t total = size * nmemb;

    if (s_vp.stop_requested) return 0;
    s_net_bytes_rx += (int64_t)total;

    size_t written = 0;
    while (written < total && !s_vp.stop_requested) {
        int fill = __atomic_load_n(&demux->ring_fill, __ATOMIC_ACQUIRE);
        int space = demux->ring_size - fill;
        int chunk = (int)((total - written) < (size_t)space ? (total - written) : (size_t)space);

        if (chunk <= 0) {
            svcSleepThread(1000000LL); /* 1ms */
            continue;
        }

        /* Copy in at most two pieces (the ring wraps once). A per-byte
         * '%' was a software division per byte on the 3DS CPU. */
        int pos = demux->ring_write_pos;
        int first = demux->ring_size - pos;
        if (first > chunk) first = chunk;
        memcpy(demux->ring_data + pos, (uint8_t *)ptr + written, first);
        if (chunk > first)
            memcpy(demux->ring_data, (uint8_t *)ptr + written + first, chunk - first);
        pos += chunk;
        if (pos >= demux->ring_size) pos -= demux->ring_size;
        demux->ring_write_pos = pos;
        __atomic_fetch_add(&demux->ring_fill, chunk, __ATOMIC_RELEASE);
        written += chunk;
    }

    return written;
}

/* ── HLS (Plex universal transcoder, protocol=hls) ─────────────────── */

/*
 * Plex's HLS transcode output is one continuous MPEG-TS muxer cut into
 * segments, so fetching the segments in order and appending them to the
 * ring buffer gives the demuxer a normal TS stream. The media playlist
 * lists the whole duration up front; a segment that isn't transcoded yet
 * simply takes longer to answer.
 */

typedef struct { char *data; size_t size, cap; } mem_buf_t;

static size_t mem_write_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    mem_buf_t *b = (mem_buf_t *)ud;
    size_t n = size * nmemb;
    if (s_vp.stop_requested) return 0;
    if (b->size + n + 1 > b->cap) {
        size_t cap = (b->cap + n + 1) * 2;
        if (cap > 2 * 1024 * 1024) return 0; /* playlists are small */
        char *p = realloc(b->data, cap);
        if (!p) return 0;
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->size, ptr, n);
    b->size += n;
    b->data[b->size] = '\0';
    return n;
}

/* Resolve a playlist entry against the playlist URL, and carry the
 * X-Plex-Token over if the entry has no query of its own. */
static void hls_resolve(const char *base, const char *ref, char *out, size_t n)
{
    if (strncmp(ref, "http://", 7) == 0 || strncmp(ref, "https://", 8) == 0) {
        snprintf(out, n, "%s", ref);
    } else if (ref[0] == '/') {
        const char *p = strstr(base, "://");
        p = p ? strchr(p + 3, '/') : NULL;
        int host_len = p ? (int)(p - base) : (int)strlen(base);
        snprintf(out, n, "%.*s%s", host_len, base, ref);
    } else {
        const char *q = strchr(base, '?');
        int len = q ? (int)(q - base) : (int)strlen(base);
        while (len > 0 && base[len - 1] != '/') len--;
        snprintf(out, n, "%.*s%s", len, base, ref);
    }
    if (!strchr(ref, '?')) {
        const char *tok = strstr(base, "X-Plex-Token=");
        if (tok) {
            size_t cur = strlen(out);
            int tlen = (int)strcspn(tok, "&");
            snprintf(out + cur, n - cur, "?%.*s", tlen, tok);
        }
    }
}

static bool hls_get_text(CURL *curl, const char *url, mem_buf_t *b, long *code)
{
    b->size = 0;
    if (b->data) b->data[0] = '\0';
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, mem_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, b);
    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, code);
    return res == CURLE_OK && b->data && b->size > 0;
}

/* ── Parallel segment download ─────────────────────────────────────
 * A single connection to a remote server only managed ~70 KB/s on real
 * hardware (2026-11-28; LAN and Azahar were fast), slower than the video.
 * Remote streams therefore download the next segments over extra
 * connections at the same time. Segments land in memory and are fed to
 * the ring buffer strictly in order, the head segment as its bytes
 * arrive, so playback still starts on the first bytes. */

#define HLS_PAR_MAX   3
#define HLS_SEG_MAX   (8 * 1024 * 1024)

typedef struct {
    CURL   *h;
    bool    active, done;
    int     idx, attempts;
    u8     *data;
    size_t  len, cap, pushed;
    u64     t_start;
} hls_slot_t;

static CURL *s_seg_handles[HLS_PAR_MAX];

static size_t seg_write_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    hls_slot_t *sl = (hls_slot_t *)ud;
    size_t n = size * nmemb;
    if (s_vp.stop_requested) return 0;
    if (sl->len + n > sl->cap) {
        size_t cap = sl->cap ? sl->cap : 256 * 1024;
        while (cap < sl->len + n) cap *= 2;
        if (cap > HLS_SEG_MAX) return 0;
        u8 *p = realloc(sl->data, cap);
        if (!p) return 0;
        sl->data = p;
        sl->cap = cap;
    }
    memcpy(sl->data + sl->len, ptr, n);
    sl->len += n;
    s_net_bytes_rx += (int64_t)n;
    return n;
}

/* Copy as much as fits into the ring right now; returns bytes taken */
static int ring_push_some(const u8 *src, int n)
{
    demux_ctx_t *d = &s_vp.demux;
    int fill = __atomic_load_n(&d->ring_fill, __ATOMIC_ACQUIRE);
    int chunk = d->ring_size - fill;
    if (chunk > n) chunk = n;
    if (chunk <= 0) return 0;
    int pos = d->ring_write_pos;
    int first = d->ring_size - pos;
    if (first > chunk) first = chunk;
    memcpy(d->ring_data + pos, src, first);
    if (chunk > first) memcpy(d->ring_data, src + first, chunk - first);
    pos += chunk;
    if (pos >= d->ring_size) pos -= d->ring_size;
    d->ring_write_pos = pos;
    __atomic_fetch_add(&d->ring_fill, chunk, __ATOMIC_RELEASE);
    return chunk;
}

/* Append the playlist's segment URLs beyond the n already known */
static void hls_collect(const char *base, mem_buf_t *pl, char ***urls, int *n, int *cap)
{
    int index = 0;
    char *save = NULL;
    for (char *line = strtok_r(pl->data, "\r\n", &save); line;
         line = strtok_r(NULL, "\r\n", &save)) {
        if (!line[0] || line[0] == '#') continue;
        if (index++ < *n) continue;
        if (*n >= *cap) {
            int nc = *cap ? *cap * 2 : 256;
            char **p = realloc(*urls, nc * sizeof(char *));
            if (!p) return;
            *urls = p;
            *cap = nc;
        }
        char *u = malloc(2048);
        if (!u) return;
        hls_resolve(base, line, u, 2048);
        (*urls)[(*n)++] = u;
    }
}

static void slot_start(CURLM *m, hls_slot_t *sl, const char *url)
{
    CURL *h = sl->h;
    curl_easy_reset(h);
    px_curl_use_share(h);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, seg_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, sl);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 65536L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "Plex-3DS/" APP_VERSION);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(h, CURLOPT_FAILONERROR, 1L);
    sl->len = 0;
    sl->pushed = 0;
    sl->done = false;
    sl->active = true;
    sl->t_start = osGetTime();
    curl_multi_add_handle(m, h);
}

static bool hls_fetch_segments(CURL *curl, const char *url, mem_buf_t *pl)
{
    bool ok = false;
    int par = strncmp(url, "https://", 8) == 0 ? HLS_PAR_MAX : 1;
    char **urls = NULL;
    int n_urls = 0, cap_urls = 0;
    bool ended = strstr(pl->data, "#EXT-X-ENDLIST") != NULL;
    hls_collect(url, pl, &urls, &n_urls, &cap_urls);

    CURLM *m = curl_multi_init();
    hls_slot_t slots[HLS_PAR_MAX];
    memset(slots, 0, sizeof(slots));
    for (int i = 0; i < par; i++) {
        if (!s_seg_handles[i]) s_seg_handles[i] = curl_easy_init();
        slots[i].h = s_seg_handles[i];
        if (!slots[i].h) par = i;
    }
    if (!m || par < 1) goto done;
    if (par > 1) log_write("HLS: downloading %d segments at a time", par);

    int next_start = 0, head = 0, empty_refreshes = 0;
    u64 last_refresh = osGetTime();
    while (!s_vp.stop_requested) {
        /* Keep up to `par` downloads going, never more than par ahead */
        for (int i = 0; i < par; i++) {
            if (!slots[i].active && next_start < n_urls && next_start < head + par) {
                slots[i].idx = next_start;
                slots[i].attempts = 0;
                slot_start(m, &slots[i], urls[next_start]);
                next_start++;
            }
        }

        int running = 0;
        curl_multi_perform(m, &running);
        int q;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(m, &q))) {
            if (msg->msg != CURLMSG_DONE) continue;
            hls_slot_t *sl = NULL;
            for (int i = 0; i < par; i++) if (slots[i].h == msg->easy_handle) sl = &slots[i];
            if (!sl) continue;
            CURLcode res = msg->data.result;
            long code = 0;
            curl_easy_getinfo(sl->h, CURLINFO_RESPONSE_CODE, &code);
            curl_multi_remove_handle(m, sl->h);
            if (res != CURLE_OK) {
                if (s_vp.stop_requested) break;
                if (sl->pushed == 0 && ++sl->attempts < 3) {
                    log_write("HLS: segment %d retry (%s)", sl->idx, curl_easy_strerror(res));
                    svcSleepThread(500000000LL);
                    int a = sl->attempts;
                    slot_start(m, sl, urls[sl->idx]);
                    sl->attempts = a;
                    continue;
                }
                log_write("HLS: segment %d failed: %s http=%ld", sl->idx,
                          curl_easy_strerror(res), code);
                snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                         "Segment failed (HTTP %ld)", code);
                goto done;
            }
            sl->done = true;
            if (sl->idx < 3) {
                double t_tls = 0, t_first = 0, t_total = 0;
                curl_easy_getinfo(sl->h, CURLINFO_APPCONNECT_TIME, &t_tls);
                curl_easy_getinfo(sl->h, CURLINFO_STARTTRANSFER_TIME, &t_first);
                curl_easy_getinfo(sl->h, CURLINFO_TOTAL_TIME, &t_total);
                log_write("PERF: segment %d: TLS %d ms, first byte %d ms, done %d ms, "
                          "%d KB, %d KB/s (%d ms after play)", sl->idx,
                          (int)(t_tls * 1000), (int)(t_first * 1000), (int)(t_total * 1000),
                          (int)(sl->len / 1024),
                          t_total > 0 ? (int)(sl->len / 1024 / t_total) : 0,
                          (int)(osGetTime() - s_play_start_ms));
            }
        }
        if (s_vp.stop_requested) break;

        /* Feed the head segment into the ring, in order */
        bool ring_full = false;
        for (int i = 0; i < par; i++) {
            hls_slot_t *sl = &slots[i];
            if (!sl->active || sl->idx != head) continue;
            if (sl->pushed < sl->len) {
                int got = ring_push_some(sl->data + sl->pushed, (int)(sl->len - sl->pushed));
                sl->pushed += got;
                if (sl->pushed < sl->len) ring_full = true;
            }
            if (sl->done && sl->pushed == sl->len) {
                sl->active = false;
                head++;
            }
            break;
        }

        if (head >= n_urls) {
            if (ended) { ok = true; break; }
            if (osGetTime() - last_refresh >= 2000) {
                last_refresh = osGetTime();
                long code = 0;
                if (!hls_get_text(curl, url, pl, &code)) {
                    log_write("HLS: playlist refresh failed, http=%ld", code);
                    goto done;
                }
                int before = n_urls;
                ended = strstr(pl->data, "#EXT-X-ENDLIST") != NULL;
                hls_collect(url, pl, &urls, &n_urls, &cap_urls);
                if (n_urls == before && ++empty_refreshes > 5 && head > 0) { ok = true; break; }
            } else {
                svcSleepThread(20000000LL);
            }
            continue;
        }

        if (ring_full) svcSleepThread(3000000LL);
        else if (running > 0) curl_multi_wait(m, NULL, 0, 20, NULL);
        else svcSleepThread(2000000LL);
    }
    if (s_vp.stop_requested) ok = true;
    log_write("HLS: finished after %d segments", head);

done:
    if (m) {
        for (int i = 0; i < par; i++)
            if (slots[i].h) curl_multi_remove_handle(m, slots[i].h);
        curl_multi_cleanup(m);
    }
    for (int i = 0; i < HLS_PAR_MAX; i++) free(slots[i].data);
    for (int i = 0; i < n_urls; i++) free(urls[i]);
    free(urls);
    return ok;
}

/* Returns true when the whole playlist was fetched (or stop was asked). */
static bool hls_run(CURL *curl)
{
    char *url = malloc(2048), *seg = malloc(2048);
    mem_buf_t pl = {0};
    bool ok = false;
    long code = 0;
    if (!url || !seg) goto out;
    snprintf(url, 2048, "%s", s_vp.url);

    /* Master playlist -> first variant (Plex returns a single one) */
    for (int hop = 0; hop < 3; hop++) {
        if (!hls_get_text(curl, url, &pl, &code)) {
            log_write("HLS: playlist fetch failed, http=%ld", code);
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                     "Server refused the stream (HTTP %ld)", code);
            goto out;
        }
        {
            double t_tls = 0, t_total = 0;
            curl_easy_getinfo(curl, CURLINFO_APPCONNECT_TIME, &t_tls);
            curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &t_total);
            log_write("PERF: playlist %d: TLS %d ms, done %d ms", hop,
                      (int)(t_tls * 1000), (int)(t_total * 1000));
        }
        if (!strstr(pl.data, "#EXT-X-STREAM-INF")) break;
        char *line = strtok(pl.data, "\r\n");
        char *variant = NULL;
        bool next_is_uri = false;
        for (; line; line = strtok(NULL, "\r\n")) {
            if (strncmp(line, "#EXT-X-STREAM-INF", 17) == 0) { next_is_uri = true; continue; }
            if (next_is_uri && line[0] && line[0] != '#') { variant = line; break; }
        }
        if (!variant) { log_write("HLS: master playlist without variant"); goto out; }
        hls_resolve(url, variant, seg, 2048);
        snprintf(url, 2048, "%s", seg);
    }

    ok = hls_fetch_segments(curl, url, &pl);

out:
    free(url);
    free(seg);
    free(pl.data);
    return ok;
}

static void net_thread_func(void *arg)
{
    (void)arg;
    log_write("NET: thread started");
    /* One handle for the whole app run: its open connection (and TLS
     * session) carries over to the next play or seek */
    static CURL *s_net_curl;
    if (s_net_curl) curl_easy_reset(s_net_curl);
    else s_net_curl = curl_easy_init();
    CURL *curl = s_net_curl;
    px_curl_use_share(curl);
    if (!curl) {
        log_write("NET: curl_easy_init failed");
        snprintf(s_vp.error_msg, sizeof(s_vp.error_msg), "curl init failed");
        s_vp.state = VIDEO_ERROR;
        return;
    }
    log_write("NET: fetching URL (len=%d)", (int)strlen(s_vp.url));

    curl_easy_setopt(curl, CURLOPT_URL, s_vp.url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, net_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &s_vp.demux);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 65536L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Plex-3DS/" APP_VERSION);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L); /* server may need time to start transcoding */
    /* An HTTP error page must not be fed to the demuxer as video */
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);

    if (strstr(s_vp.url, ".m3u8")) {
        bool ok = hls_run(curl);
        if (!ok && !s_vp.stop_requested) {
            if (!s_vp.error_msg[0])
                snprintf(s_vp.error_msg, sizeof(s_vp.error_msg), "HLS stream failed");
            s_vp.state = VIDEO_ERROR;
        }
        __atomic_store_n(&s_vp.demux.ring_finished, true, __ATOMIC_RELEASE);
        return;
    }

    /* Retry on transient network failures (WiFi drops, peer resets) */
    #define NET_MAX_RETRIES 3
    CURLcode res = CURLE_OK;
    long http_code = 0;

    for (int attempt = 0; attempt <= NET_MAX_RETRIES && !s_vp.stop_requested; attempt++) {
        if (attempt > 0) {
            log_write("NET: retry %d/%d after transient failure", attempt, NET_MAX_RETRIES);
            svcSleepThread(2000000000LL); /* 2s backoff */
        }

        res = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        log_write("NET: curl done, result=%d (%s), http=%ld, ring_fill=%d attempt=%d",
                  res, curl_easy_strerror(res), http_code,
                  __atomic_load_n(&s_vp.demux.ring_fill, __ATOMIC_ACQUIRE), attempt);

        /* Success or non-retryable: stop */
        if (res == CURLE_OK || res == CURLE_WRITE_ERROR /* stop_requested */)
            break;

        /* A retry restarts the transfer from byte 0 (the transcode
         * stream has no usable Range resume). If any bytes already reached
         * the ring the demuxer has consumed part of the stream, and a
         * restart would splice duplicate TS data into it — corruption.
         * Only retry failures that happened before first byte. */
        if (s_net_bytes_rx > 0) {
            log_write("NET: mid-stream failure after %lld bytes — not retrying",
                      (long long)s_net_bytes_rx);
            break;
        }

        /* Retryable: connection lost, timeout, recv error */
        if (res != CURLE_RECV_ERROR && res != CURLE_OPERATION_TIMEDOUT
            && res != CURLE_COULDNT_CONNECT && res != CURLE_GOT_NOTHING)
            break;
    }

    if (res != CURLE_OK && res != CURLE_WRITE_ERROR && !s_vp.stop_requested) {
        if (http_code >= 400)
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                     "Server refused the stream (HTTP %ld)", http_code);
        else if (http_code > 0)
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                     "HTTP %ld: %s", http_code, curl_easy_strerror(res));
        else
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                     "Network error: %s", curl_easy_strerror(res));
        s_vp.state = VIDEO_ERROR;
    }

    __atomic_store_n(&s_vp.demux.ring_finished, true, __ATOMIC_RELEASE);
}

/* ── Audio decode + output ─────────────────────────────────────────── */

static bool init_audio_decoder(demux_ctx_t *demux)
{
    if (demux->audio_stream_idx < 0) {
        log_write("AUDIO: no audio stream found");
        return false;
    }

    AVFormatContext *fmt = (AVFormatContext *)demux->fmt_ctx;
    AVCodecParameters *par = fmt->streams[demux->audio_stream_idx]->codecpar;

    log_write("AUDIO: codec_id=%d sample_rate=%d channels=%d",
              par->codec_id, par->sample_rate, par->channels);

    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        log_write("AUDIO: avcodec_find_decoder FAILED for codec_id=%d", par->codec_id);
        return false;
    }
    log_write("AUDIO: found decoder '%s'", codec->name);

    s_vp.audio_dec_ctx = avcodec_alloc_context3(codec);
    if (!s_vp.audio_dec_ctx) {
        log_write("AUDIO: avcodec_alloc_context3 FAILED");
        return false;
    }

    avcodec_parameters_to_context(s_vp.audio_dec_ctx, par);

    /* TS demuxer may report 0 for sample_rate/channels until first decode.
     * Default to the transcoder's usual output: 48kHz stereo AAC. */
    if (s_vp.audio_dec_ctx->sample_rate == 0)
        s_vp.audio_dec_ctx->sample_rate = 48000;
    if (s_vp.audio_dec_ctx->channels == 0) {
        s_vp.audio_dec_ctx->channels = 2;
        s_vp.audio_dec_ctx->channel_layout = AV_CH_LAYOUT_STEREO;
    }

    int open_ret = avcodec_open2(s_vp.audio_dec_ctx, codec, NULL);
    if (open_ret < 0) {
        log_write("AUDIO: avcodec_open2 FAILED ret=%d", open_ret);
        avcodec_free_context(&s_vp.audio_dec_ctx);
        return false;
    }
    log_write("AUDIO: decoder opened (swr deferred to first frame)");

    /* swr init is deferred to decode_audio_packet — the actual sample format
     * isn't known until after the first frame is decoded (TS quirk). */
    s_vp.audio_swr_ready = false;
    s_vp.audio_sample_rate = 48000; /* default, updated on first frame */

    /* NDSP channel for video audio */
    s_vp.ndsp_channel = 1; /* channel 0 is used by audio player */
    ndspChnSetInterp(s_vp.ndsp_channel, NDSP_INTERP_POLYPHASE);
    ndspChnSetRate(s_vp.ndsp_channel, (float)s_vp.audio_sample_rate);
    ndspChnSetFormat(s_vp.ndsp_channel, NDSP_FORMAT_STEREO_PCM16);

    float mix[12] = {0};
    mix[0] = 1.0f;
    mix[1] = 1.0f;
    ndspChnSetMix(s_vp.ndsp_channel, mix);

    /* Allocate PCM buffers in linear memory */
    for (int i = 0; i < NUM_AUDIO_BUFS; i++) {
        s_vp.pcm_bufs[i] = linearAlloc(AUDIO_BUF_SIZE * sizeof(s16) * 2);
        if (!s_vp.pcm_bufs[i]) return false;
        memset(&s_vp.wave_bufs[i], 0, sizeof(ndspWaveBuf));
        s_vp.wave_bufs[i].status = NDSP_WBUF_DONE;
    }

    return true;
}

static void decode_audio_packet(AVPacket *pkt)
{
    if (!s_vp.audio_dec_ctx) return;

    AVFrame *frame = av_frame_alloc();
    if (!frame) return;

    int ret = avcodec_send_packet(s_vp.audio_dec_ctx, pkt);
    if (ret < 0) { av_frame_free(&frame); return; }

    while (avcodec_receive_frame(s_vp.audio_dec_ctx, frame) >= 0) {
        /* Deferred swr init: now we know the real format from the decoded frame */
        if (!s_vp.audio_swr_ready) {
            if (s_vp.swr_ctx) swr_free(&s_vp.swr_ctx);
            s_vp.swr_ctx = swr_alloc();
            if (!s_vp.swr_ctx) break;

            int64_t in_layout = frame->channel_layout;
            if (!in_layout)
                in_layout = av_get_default_channel_layout(frame->channels);
            int in_rate = frame->sample_rate ? frame->sample_rate : 48000;

            av_opt_set_channel_layout(s_vp.swr_ctx, "in_channel_layout", in_layout, 0);
            av_opt_set_int(s_vp.swr_ctx, "in_sample_rate", in_rate, 0);
            av_opt_set_sample_fmt(s_vp.swr_ctx, "in_sample_fmt", frame->format, 0);

            av_opt_set_channel_layout(s_vp.swr_ctx, "out_channel_layout", AV_CH_LAYOUT_STEREO, 0);
            av_opt_set_int(s_vp.swr_ctx, "out_sample_rate", in_rate, 0);
            av_opt_set_sample_fmt(s_vp.swr_ctx, "out_sample_fmt", AV_SAMPLE_FMT_S16, 0);

            if (swr_init(s_vp.swr_ctx) < 0) {
                log_write("AUDIO: swr_init FAILED (deferred) fmt=%d rate=%d ch=%d",
                          frame->format, in_rate, frame->channels);
                swr_free(&s_vp.swr_ctx);
                break;
            }

            s_vp.audio_sample_rate = in_rate;
            ndspChnSetRate(s_vp.ndsp_channel, (float)in_rate);
            s_vp.audio_swr_ready = true;
            log_write("AUDIO: swr init OK (deferred) fmt=%d rate=%d ch=%d",
                      frame->format, in_rate, frame->channels);
        }

        /* Find a free NDSP buffer */
        ndspWaveBuf *wbuf = &s_vp.wave_bufs[s_vp.audio_buf_idx];

        /* Wait for buffer to be free. No timeout here: while paused this
         * legitimately takes arbitrarily long, and proceeding anyway would
         * resubmit a buffer NDSP still owns (queue corruption). Stop breaks
         * the wait. */
        while ((wbuf->status == NDSP_WBUF_QUEUED || wbuf->status == NDSP_WBUF_PLAYING)
               && !s_vp.stop_requested) {
            svcSleepThread(1000000LL);
        }
        if (s_vp.stop_requested) break;

        /* Convert to s16 stereo */
        int out_samples = swr_convert(s_vp.swr_ctx,
            (uint8_t **)&s_vp.pcm_bufs[s_vp.audio_buf_idx], AUDIO_BUF_SIZE,
            (const uint8_t **)frame->extended_data, frame->nb_samples);

        if (out_samples > 0) {
            /* Store PTS for A/V sync before queuing */
            double frame_pts = -1.0;
            if (frame->pts != AV_NOPTS_VALUE && s_vp.demux.fmt_ctx) {
                AVFormatContext *fmt = (AVFormatContext *)s_vp.demux.fmt_ctx;
                AVRational tb = fmt->streams[s_vp.demux.audio_stream_idx]->time_base;
                frame_pts = frame->pts * (double)tb.num / (double)tb.den;
            }
            s_vp.audio_buf_pts[s_vp.audio_buf_idx] = frame_pts;

            wbuf->data_vaddr = s_vp.pcm_bufs[s_vp.audio_buf_idx];
            wbuf->nsamples = out_samples;
            DSP_FlushDataCache(s_vp.pcm_bufs[s_vp.audio_buf_idx],
                               out_samples * sizeof(s16) * 2);
            ndspChnWaveBufAdd(s_vp.ndsp_channel, wbuf);
            s_vp.audio_playing = true;

            s_vp.audio_buf_idx = (s_vp.audio_buf_idx + 1) % NUM_AUDIO_BUFS;
        }
    }

    av_frame_free(&frame);
}

/* ── Decode thread ─────────────────────────────────────────────────── */

/* Zero most of this thread's stack before decoding. The stack is reused
 * heap memory, and the software decoder misbehaved only on recycled
 * memory (see sw_decode.c). Must stay below the 512 KB thread stack. */
static void __attribute__((noinline)) scrub_stack(void)
{
    volatile char buf[384 * 1024];
    memset((char *)buf, 0, sizeof(buf));
    __asm__ volatile("" ::: "memory");
}

static void decode_thread_func(void *arg)
{
    (void)arg;
    scrub_stack();

    if (!s_vp.is_local) {
        log_write("DEC: thread started, waiting for prefetch (%d bytes)", PREFETCH_BYTES);

        /* Wait for prefetch */
        while (!s_vp.stop_requested) {
            if (__atomic_load_n(&s_vp.demux.ring_fill, __ATOMIC_ACQUIRE) >= PREFETCH_BYTES
                || __atomic_load_n(&s_vp.demux.ring_finished, __ATOMIC_ACQUIRE))
                break;
            svcSleepThread(10000000LL); /* 10ms */
        }
        if (s_vp.stop_requested) { log_write("DEC: stop during prefetch"); return; }

        log_write("DEC: prefetch done after %d ms, fill=%d finished=%d",
                  (int)(osGetTime() - s_play_start_ms),
                  __atomic_load_n(&s_vp.demux.ring_fill, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&s_vp.demux.ring_finished, __ATOMIC_ACQUIRE));
    } else {
        log_write("DEC: thread started (local file, no prefetch)");
    }

    /* Init demuxer */
    if (!demux_init(&s_vp.demux)) {
        log_write("DEC: demux_init FAILED");
        /* Keep the network thread's reason (e.g. HTTP 400) if it has one */
        if (!s_vp.error_msg[0])
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                     "Could not read the video stream");
        s_vp.state = VIDEO_ERROR;
        return;
    }

    /* Local files seek in-place instead of restarting the transcode.
     * After a successful seek the file's own PTS already reflect the
     * position, so the additive seek offset must be zeroed. */
    if (s_vp.is_local && s_vp.seek_offset_ticks > 0) {
        if (demux_seek(&s_vp.demux, s_vp.seek_offset_ticks)) {
            log_write("DEC: local seek to %lld ticks OK",
                      (long long)s_vp.seek_offset_ticks);
            s_vp.seek_offset_ticks = 0;
        } else {
            log_write("DEC: local seek FAILED, playing from start");
            s_vp.seek_offset_ticks = 0;
            s_vp.position_ticks = 0;
        }
    }
    log_write("DEC: demux OK video=%dx%d vidx=%d aidx=%d",
              s_vp.demux.video_width, s_vp.demux.video_height,
              s_vp.demux.video_stream_idx, s_vp.demux.audio_stream_idx);
    {
        AVFormatContext *fmt = (AVFormatContext *)s_vp.demux.fmt_ctx;
        if (fmt && s_vp.demux.video_stream_idx >= 0) {
            AVCodecParameters *cp = fmt->streams[s_vp.demux.video_stream_idx]->codecpar;
            AVRational fr = fmt->streams[s_vp.demux.video_stream_idx]->avg_frame_rate;
            /* profile 66 = Baseline, 77 = Main, 100 = High; video_delay > 0 means B-frames */
            log_write("DEC: h264 profile=%d level=%d b_frames=%d fps=%d/%d",
                      cp->profile, cp->level, cp->video_delay, fr.num, fr.den);
        }
    }

    /* Hardware (MVD, New 3DS) or software (FFmpeg) decoding */
    s_vp.use_sw = s_force_sw || !mvd_is_available();
    s_vp.last_video_pts = -1.0;
    if (s_vp.use_sw) {
        AVFormatContext *fmt = (AVFormatContext *)s_vp.demux.fmt_ctx;
        AVStream *st = fmt->streams[s_vp.demux.video_stream_idx];
        if (!sw_init(&s_vp.sw, st->codecpar, av_q2d(st->time_base),
                     s_vp.demux.video_width, s_vp.demux.video_height)) {
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg), "Software video decoder failed to start");
            s_vp.state = VIDEO_ERROR;
            demux_cleanup(&s_vp.demux);
            return;
        }
        /* The rest of the player reads frame sizes from the mvd context */
        memset(&s_vp.mvd, 0, sizeof(s_vp.mvd));
        s_vp.mvd.width = s_vp.sw.buf_w;
        s_vp.mvd.height = s_vp.sw.buf_h;
        log_write("DEC: software decoding%s", s_force_sw ? " (Old 3DS mode)" : "");
    } else {
        if (!mvd_init(&s_vp.mvd, s_vp.demux.video_width, s_vp.demux.video_height)) {
            log_write("DEC: mvd_init FAILED");
            snprintf(s_vp.error_msg, sizeof(s_vp.error_msg), "MVD init failed (New 3DS?)");
            s_vp.state = VIDEO_ERROR;
            demux_cleanup(&s_vp.demux);
            return;
        }
        log_write("DEC: MVD OK %dx%d", s_vp.mvd.width, s_vp.mvd.height);
    }

    if (s_vp.is_3d) {
        /* SBS: each eye sees half the frame width */
        s_vp.display_width = s_vp.demux.video_width / 2;
        s_vp.display_height = s_vp.demux.video_height;
    } else {
        s_vp.display_width = s_vp.demux.video_width;
        s_vp.display_height = s_vp.demux.video_height;
    }

    /* Init frame queue between decode and convert threads */
    /* Software frames may arrive pre-tiled at texture width (Y2R) */
    fq_init(&s_vp.fq, (s_vp.use_sw && s_vp.sw.tex_w > s_vp.mvd.width) ? s_vp.sw.tex_w
                                                                       : s_vp.mvd.width,
            s_vp.mvd.height);

    /* Send SPS/PPS (only for AVCC/MP4 — TS has them inline) */
    if (s_vp.use_sw) {
        /* FFmpeg reads SPS/PPS itself */
    } else if (s_vp.demux.video_extradata && s_vp.demux.video_extradata_size > 0) {
        log_write("DEC: sending SPS/PPS from extradata (%d bytes)", s_vp.demux.video_extradata_size);
        mvd_send_sps_pps(&s_vp.mvd, s_vp.demux.video_extradata,
                          s_vp.demux.video_extradata_size);
    } else {
        log_write("DEC: no extradata — TS stream, SPS/PPS inline in NAL units");
        s_vp.mvd.sps_sent = true; /* skip the gate in decode_packet */
    }

    /* Init audio decoder */
    init_audio_decoder(&s_vp.demux);

    LightLock_Lock(&s_vp.state_lock);
    s_vp.state = VIDEO_PLAYING;
    LightLock_Unlock(&s_vp.state_lock);

    s_vp.first_frame = true;
    s_vp.pts_pending_n = 0;   /* leftovers from the last video mis-timed its first frames */
    s_vp.seen_keyframe = false;
    s_vp.key_pts = -1.0;
    wall_clock_reset();
    if (!s_vp.audio_dec_ctx)
        log_write("SYNC: no audio decoder, pacing video by wall clock");

    /* Main decode loop */
    AVPacket *pkt = av_packet_alloc();
    if (!pkt) return;

    while (!s_vp.stop_requested) {
        bool is_video = false;
        int ret = demux_read_packet(&s_vp.demux, pkt, &is_video);
        if (ret < 0) break; /* EOF or error */

        /* Start on a keyframe: anything before it refers to pictures we
         * never got and decodes as smeared, blocky garbage. */
        if (is_video && !s_vp.seen_keyframe) {
            static int skipped;
            if (!(pkt->flags & AV_PKT_FLAG_KEY)) {
                skipped++;
                av_packet_unref(pkt);
                continue;
            }
            s_vp.seen_keyframe = true;
            if (pkt->pts != AV_NOPTS_VALUE) {
                AVFormatContext *fmt = (AVFormatContext *)s_vp.demux.fmt_ctx;
                AVRational tb = fmt->streams[s_vp.demux.video_stream_idx]->time_base;
                s_vp.key_pts = pkt->pts * (double)tb.num / (double)tb.den;
            }
            log_write("DEC: starting at keyframe pts=%.3f (%d packets skipped)",
                      s_vp.key_pts, skipped);
            skipped = 0;
        }

        if (is_video && s_vp.use_sw) {
            /* Running late (CPU too slow): skip B-frames until caught up */
            double a = get_master_clock(-1.0);
            if (a >= 0.0 && s_vp.last_video_pts >= 0.0) {
                double late = a - s_vp.last_video_pts;
                int lvl = s_vp.sw.skip_level;
                if (late > 0.6) lvl = 2;                 /* also skip deblocking */
                else if (late > 0.25 && lvl < 1) lvl = 1; /* drop B-frames */
                else if (late < 0.05) lvl = 0;
                else if (late < 0.15 && lvl == 2) lvl = 1;
                sw_set_skip_level(&s_vp.sw, lvl);
            }
            /* Never outrun the display: wait while the frame queue is full
             * (if audio fails nothing else slows decoding down) */
            while (s_vp.fq.count >= FRAME_QUEUE_SIZE && !s_vp.stop_requested)
                svcSleepThread(2000000LL);
            sw_decode_packet(&s_vp.sw, pkt, sw_on_frame);
            static int sw_pkts;
            if (++sw_pkts % 240 == 0) {
                static int last_frames;
                static u32 last_dec, last_conv;
                if (s_vp.sw.frames < last_frames ||
                    s_vp.sw.dec_us_total < last_dec || s_vp.sw.conv_us_total < last_conv) {
                    last_frames = 0; last_dec = 0; last_conv = 0;   /* new session */
                }
                int nf = s_vp.sw.frames - last_frames;
                if (nf <= 0) nf = 1;
                log_write("SW: %d packets, %d pictures, skip level %d; per picture: "
                          "decode %.1f ms, colour %.1f ms%s",
                          sw_pkts, s_vp.sw.frames, s_vp.sw.skip_level,
                          (s_vp.sw.dec_us_total - last_dec) / 1000.0 / nf,
                          (s_vp.sw.conv_us_total - last_conv) / 1000.0 / nf,
                          s_vp.sw.y2r_state > 0 ? " (Y2R)" : "");
                last_frames = s_vp.sw.frames;
                last_dec = s_vp.sw.dec_us_total;
                last_conv = s_vp.sw.conv_us_total;
            }
        } else if (is_video) {
            u64 mt0 = svcGetSystemTick();
            bool got_frame = mvd_decode_packet(&s_vp.mvd, pkt->data, pkt->size);

            /* Packet PTS in seconds (decode order) */
            if (pkt->pts != AV_NOPTS_VALUE) {
                AVFormatContext *fmt = (AVFormatContext *)s_vp.demux.fmt_ctx;
                AVRational tb = fmt->streams[s_vp.demux.video_stream_idx]->time_base;
                pts_pending_add(pkt->pts * (double)tb.num / (double)tb.den);
            }

            /* One packet can release zero, one or several pictures */
            static int n_pkts, n_none, n_multi;
            int outs = 0;
            for (; got_frame && outs < 4; outs++) {
                handle_decoded_frame();
                got_frame = mvd_render_more(&s_vp.mvd);
            }
            n_pkts++;
            if (outs == 0) n_none++;
            if (outs > 1) n_multi++;
            static u64 mvd_ticks;
            mvd_ticks += svcGetSystemTick() - mt0;
            if (n_pkts % 480 == 0) {
                log_write("PERF: hardware decode %.1f ms per packet (incl. copy to queue)",
                          (double)mvd_ticks / (SYSCLOCK_ARM11 / 1000.0) / 480.0);
                mvd_ticks = 0;
            }
            if (n_pkts % 480 == 0)
                log_write("MVD: %d packets, %d gave no picture, %d gave several, %d pts pending",
                          n_pkts, n_none, n_multi, s_vp.pts_pending_n);
        } else {
            decode_audio_packet(pkt);
        }

        av_packet_unref(pkt);
    }

    av_packet_free(&pkt);

    if (!s_vp.stop_requested) {
        LightLock_Lock(&s_vp.state_lock);
        s_vp.state = VIDEO_STOPPED;
        LightLock_Unlock(&s_vp.state_lock);
    }

    /* Frame queue is freed in video_player_stop() after the convert
     * thread is joined — freeing it here would yank buffers out from
     * under a convert thread that is still tiling a popped frame. */
}

/* ── Convert thread (Morton tiling + A/V sync) ─────────────────────── */

static void convert_thread_func(void *arg)
{
    (void)arg;
    log_write("CONV: thread started");

    /* A/V sync thresholds — wider margins reduce sleep churn */
    const double ahead_thr  = s_vp.is_3d ? 0.025 : 0.020;
    const double behind_thr = s_vp.is_3d ? 0.250 : 0.150;

    while (!s_vp.stop_requested) {
        /* Wait for a frame in the queue */
        double next_pts = fq_peek_pts(&s_vp.fq);
        if (next_pts < 0) {
            svcSleepThread(2000000LL); /* 2ms — no frame yet */
            continue;
        }

        /* A/V sync: wait for audio to catch up (ThirdTube approach).
         * This sleep doesn't block audio because audio is decoded
         * in the decode thread, not here. */
        /* Paused: hold the current picture */
        if (s_vp.state == VIDEO_PAUSED) {
            svcSleepThread(10000000LL);
            continue;
        }

        double audio_pos = get_master_clock(next_pts);
        if (audio_pos >= 0 && next_pts - audio_pos > ahead_thr) {
            double sleep_sec = next_pts - audio_pos - (ahead_thr * 0.5);
            if (sleep_sec > 0.1) sleep_sec = 0.1;
            if (sleep_sec > 0)
                svcSleepThread((s64)(sleep_sec * 1000000000.0));
            continue; /* re-check after sleep */
        }

        /* If video is behind audio, batch-skip to latest frame.
         * Draining the queue in one lock avoids the peek→drop→peek
         * churn that causes visible stuttering on 3D.
         * Fall through to tile the surviving frame immediately. */
        if (audio_pos >= 0 && audio_pos - next_pts > behind_thr) {
            LightLock_Lock(&s_vp.fq.lock);
            while (s_vp.fq.count > 1) {
                s_vp.fq.read_idx = (s_vp.fq.read_idx + 1) % FRAME_QUEUE_SIZE;
                s_vp.fq.count--;
            }
            LightLock_Unlock(&s_vp.fq.lock);
            /* fall through to pop+tile the surviving frame */
        }

        /* Pop the frame and tile it into a texture */
        queued_frame_t *f = fq_pop(&s_vp.fq);
        if (!f || !f->data) continue;

        /* Morton tiling into the write texture.
         * tex_initialized is published with release semantics after the
         * main thread finishes init_frame_texture(); acquire here makes
         * the texture/index/table writes visible. After that point
         * tex_write_idx is only ever modified by this thread. */
        if (!__atomic_load_n(&s_vp.tex_initialized, __ATOMIC_ACQUIRE))
            continue;
        int write_idx = s_vp.tex_write_idx;
        u64 ct0 = svcGetSystemTick();
        if (s_vp.frame_tex[write_idx].data) {
            if (f->tiled && !s_vp.is_3d) {
                /* Already in tile order: one straight copy */
                int max = s_vp.frame_tex[write_idx].width *
                          s_vp.frame_tex[write_idx].height * 2;
                memcpy(s_vp.frame_tex[write_idx].data, f->data,
                       f->bytes < max ? f->bytes : max);
                C3D_TexFlush(&s_vp.frame_tex[write_idx]);
            } else if (s_vp.is_3d) {
                /* SBS 3D: single-pass interleaved tiling.
                 * Tile both halves per row so each source row is only
                 * fetched once from memory (hot in L1 data cache). */
                int half_w = f->width / 2;
                int row_bytes = f->width * 2;
                u8 *tex_left = (u8 *)s_vp.frame_tex[write_idx].data;
                u8 *tex_right = (u8 *)s_vp.frame_tex_right[write_idx].data;

                int dst_row = 0, y_count = 0;
                for (int y = 0; y < f->height; y++) {
                    const u8 *row = f->data + y * row_bytes;

                    /* Prefetch next source row into L1 cache */
                    if (y + 1 < f->height)
                        __builtin_prefetch(row + row_bytes, 0, 1);

                    /* Left half then right half — same row, one cache fetch */
                    tile_row_morton(tex_left, dst_row, row, half_w);
                    tile_row_morton(tex_right, dst_row, row + half_w * 2, half_w);

                    dst_row += s_inc_y[y_count++];
                }
                C3D_TexFlush(&s_vp.frame_tex[write_idx]);
                C3D_TexFlush(&s_vp.frame_tex_right[write_idx]);
            } else {
                /* 2D: tile full frame with unrolled inner loop */
                u8 *tex_data = (u8 *)s_vp.frame_tex[write_idx].data;

                int dst_row = 0, y_count = 0;
                for (int y = 0; y < f->height; y++) {
                    const u8 *row = f->data + y * f->width * 2;
                    tile_row_morton(tex_data, dst_row, row, f->width);
                    dst_row += s_inc_y[y_count++];
                }
                C3D_TexFlush(&s_vp.frame_tex[write_idx]);
            }

            /* Swap: tell main thread the new texture(s) are ready */
            LightLock_Lock(&s_vp.tex_lock);
            s_vp.tex_display_idx = write_idx;
            s_vp.tex_write_idx = write_idx ^ 1;
            s_vp.new_tex_ready = true;
            s_vp.frames_displayed++;
            LightLock_Unlock(&s_vp.tex_lock);

            static u64 conv_ticks;
            static int conv_n;
            conv_ticks += svcGetSystemTick() - ct0;
            if (++conv_n == 240) {
                log_write("PERF: copy to screen %.1f ms per frame (%s)",
                          (double)conv_ticks / (SYSCLOCK_ARM11 / 1000.0) / conv_n,
                          f->tiled ? "pre-tiled" : "CPU tiling");
                conv_ticks = 0;
                conv_n = 0;
            }
        }
    }
    log_write("CONV: thread exiting");
}

/* ── GPU texture setup ─────────────────────────────────────────────── */

/* Morton tiling offset tables (built once, used by convert thread) */
static void build_offset_tables(int tex_w, int tex_h);

/* Static subtex so it persists (compound literals on stack would dangle) */

static void init_frame_texture(int width, int height)
{
    /* Tile width is the MVD frame width (16-aligned), which can be wider
     * than the display width. 360p/480p need a 1024-wide texture. */
    int need_w = s_vp.mvd.width > width ? s_vp.mvd.width : width;
    if (s_vp.is_3d) need_w /= 2;
    int tex_w = (need_w > 512) ? 1024 : 512;
    int tex_h = (height > 256) ? 512 : 256; /* 512 for 3D (tall per-eye frames) */
    if (need_w > 1024 || height > 512) {
        log_write("TEX: frame %dx%d too large for a texture", need_w, height);
        snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                 "Video is too large (%dx%d). Pick a lower quality.", need_w, height);
        s_vp.display_width = 0;   /* don't retry every frame */
        return;
    }

    /* Double-buffered textures: convert thread writes one while GPU reads the other */
    for (int i = 0; i < 2; i++) {
        if (!C3D_TexInit(&s_vp.frame_tex[i], tex_w, tex_h, GPU_RGB565)) {
            log_write("TEX: C3D_TexInit FAILED tex[%d] %dx%d", i, tex_w, tex_h);
            return;
        }
        C3D_TexSetFilter(&s_vp.frame_tex[i], GPU_LINEAR, GPU_LINEAR);
        /* Recycled memory: don't show the last video in rows we never write */
        memset(s_vp.frame_tex[i].data, 0, s_vp.frame_tex[i].size);
        C3D_TexFlush(&s_vp.frame_tex[i]);
    }

    /* Right eye textures for stereoscopic 3D */
    if (s_vp.is_3d) {
        for (int i = 0; i < 2; i++) {
            if (!C3D_TexInit(&s_vp.frame_tex_right[i], tex_w, tex_h, GPU_RGB565)) {
                log_write("TEX: C3D_TexInit FAILED tex_right[%d] %dx%d", i, tex_w, tex_h);
                C3D_TexDelete(&s_vp.frame_tex[0]);
                C3D_TexDelete(&s_vp.frame_tex[1]);
                if (i == 1) C3D_TexDelete(&s_vp.frame_tex_right[0]);
                return;
            }
            C3D_TexSetFilter(&s_vp.frame_tex_right[i], GPU_LINEAR, GPU_LINEAR);
        }
    }

    s_subtex.width = (u16)width;
    s_subtex.height = (u16)height;
    s_subtex.left = 0.0f;
    s_subtex.top = 1.0f;
    s_subtex.right = (float)width / tex_w;
    s_subtex.bottom = 1.0f - ((float)height / tex_h);

    s_vp.tex_write_idx = 0;
    s_vp.tex_display_idx = 1;

    /* Build offset tables for Morton tiling — must happen before
     * tex_initialized is published or the convert thread can tile
     * with all-zero offset tables. 512x512 covers both texture sizes. */
    /* The row-to-row jump depends on texture width, so rebuild every time. */
    build_offset_tables(tex_w, 512);
    s_vp.tex_w = tex_w;

    /* tex_lock is initialized once in video_player_init(); re-initializing
     * it here could corrupt a lock the convert thread already holds.
     * Publish tex_initialized last (release) — the convert thread gates on
     * it (acquire) before touching any of the state set up above. */
    __atomic_store_n(&s_vp.tex_initialized, true, __ATOMIC_RELEASE);

    log_write("TEX: init OK %dx%d in %dx%d tex%s", width, height, tex_w, tex_h,
              s_vp.is_3d ? " (3D L+R)" : " (double buffered)");
}

/* Precomputed-table Morton tiling (CPU, same approach as ThirdTube).
 * Faster than GX_DisplayTransfer which serializes with GPU pipeline. */


static void build_offset_tables(int tex_w, int tex_h)
{
    const int ps = 2;
    for (int i = 0; i + 3 < tex_w; i += 4) {
        s_inc_x[i]     = 4 * ps;
        s_inc_x[i + 1] = 12 * ps;
        s_inc_x[i + 2] = 4 * ps;
        s_inc_x[i + 3] = 44 * ps;
    }
    for (int i = 0; i + 7 < tex_h; i += 8) {
        s_inc_y[i]     = 2 * ps;
        s_inc_y[i + 1] = 6 * ps;
        s_inc_y[i + 2] = 2 * ps;
        s_inc_y[i + 3] = 22 * ps;
        s_inc_y[i + 4] = 2 * ps;
        s_inc_y[i + 5] = 6 * ps;
        s_inc_y[i + 6] = 2 * ps;
        s_inc_y[i + 7] = (tex_w * 8 - 42) * ps;
    }
    s_inc_tables_built = true;
}

/**
 * Tile one row of BGR565 pixels into a Morton-tiled texture.
 * Inner loop is unrolled by 4 pixel-pairs (8 pixels) using hardcoded
 * Morton offsets [+0, +8, +32, +40] with 128-byte group stride.
 * Eliminates s_inc_x[] table lookups in the hot path.
 */
static inline void tile_row_morton(u8 *tex, int dst_row,
                                   const u8 *src, int pixel_w)
{
    int groups = pixel_w >> 3; /* pixel_w / 8 */
    int dst_pos = dst_row;

    for (int g = 0; g < groups; g++) {
        const u32 *sp = (const u32 *)(src + g * 16);
        *(u32 *)(tex + dst_pos)      = sp[0];
        *(u32 *)(tex + dst_pos + 8)  = sp[1];
        *(u32 *)(tex + dst_pos + 32) = sp[2];
        *(u32 *)(tex + dst_pos + 40) = sp[3];
        dst_pos += 128;
    }

    /* Remainder (0-6 pixels) — fall back to table for non-8-aligned widths */
    int x_base = groups * 8;
    int x_count = groups * 4;
    for (int x = x_base; x < pixel_w; x += 2) {
        *(u32 *)(tex + dst_pos) = *(const u32 *)(src + x * 2);
        dst_pos += s_inc_x[x_count++];
    }
}

/* ── Public API ────────────────────────────────────────────────────── */

bool video_player_is_supported(void)
{
    return mvd_is_available();
}

void video_player_set_force_software(bool on)
{
    s_force_sw = on;
}

bool video_player_uses_software(void)
{
    return s_force_sw || !mvd_is_available();
}

bool video_player_init(void)
{
    memset(&s_vp, 0, sizeof(s_vp));
    LightLock_Init(&s_vp.state_lock);
    LightLock_Init(&s_vp.tex_lock);
    s_vp.state = VIDEO_STOPPED;
    return true;
}

void video_player_cleanup(void)
{
    video_player_stop();
}

bool video_player_play(const char *url, int64_t duration_ticks,
                       int64_t seek_offset_ticks, vp_3d_mode_t mode_3d)
{
    s_play_start_ms = osGetTime();
    log_write("PLAY: starting video, url_len=%d seek=%lld 3d=%d",
              (int)strlen(url), (long long)seek_offset_ticks, (int)mode_3d);
    video_player_stop();

    video_player_log_memory("before play");
    snprintf(s_vp.url, sizeof(s_vp.url), "%s", url);
    s_vp.duration_ticks = duration_ticks;
    s_vp.seek_offset_ticks = seek_offset_ticks;
    s_vp.mode_3d = mode_3d;
    s_vp.is_3d = (mode_3d != VP_3D_NONE);
    s_net_bytes_rx = 0;
    s_vp.position_ticks = seek_offset_ticks;
    s_vp.first_video_pts = -1.0;
    s_vp.pts_pending_n = 0;
    s_vp.demux.format_name = s_container_fmt;
    s_vp.error_msg[0] = '\0';
    s_vp.stop_requested = false;
    s_vp.state = VIDEO_LOADING;
    s_vp.new_tex_ready = false;
    s_vp.audio_buf_idx = 0;

    /* Anything that isn't http(s) is a cached file on the SD card */
    s_vp.is_local = (strncmp(url, "http", 4) != 0);
    s_vp.demux.local_path = s_vp.is_local ? s_vp.url : NULL;

    if (!s_vp.is_local) {
        /* Allocate ring buffer (network playback only) */
        s_vp.demux.ring_data = malloc(RING_SIZE);
        if (!s_vp.demux.ring_data) return false;
        s_vp.demux.ring_size = RING_SIZE;
        s_vp.demux.ring_write_pos = 0;
        s_vp.demux.ring_read_pos = 0;
        s_vp.demux.ring_fill = 0;
        s_vp.demux.ring_finished = false;
    }

    /* Reset NDSP channel. Set the channel field now rather than in
     * init_audio_decoder so a stop() before audio init doesn't clear
     * channel 0 (the music player's channel). */
    s_vp.ndsp_channel = 1;
    ndspChnReset(1);

    /* Launch threads (-1 = any available core) */
    s32 prio = 0;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    log_write("PLAY: creating threads, prio=%ld", (long)prio);

    if (!s_vp.is_local)
    {
        /* TLS needs a deeper stack than plain HTTP. On a New 3DS, run the
         * download on the extra core so TLS decryption doesn't compete
         * with decoding and drawing on the app core. */
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        s_vp.net_thread = NULL;
        if (n3ds && !s_force_sw)
            s_vp.net_thread = threadCreate(net_thread_func, NULL,
                                           128 * 1024, prio - 1, 2, false);
        if (s_vp.net_thread) log_write("NET: download thread on core 2");
        else s_vp.net_thread = threadCreate(net_thread_func, NULL,
                                            128 * 1024, prio - 1, -1, false);
    }
    /* FFmpeg's software H.264 decoder needs far more stack than 64 KB.
     * Thread stacks live on the heap with no guard page, so an overflow
     * silently corrupted memory: decode errors and "out of memory" on the
     * next video (0.2.0-0.2.3). */
    s_vp.decode_thread = threadCreate(decode_thread_func, NULL,
                                       512 * 1024, prio - 1, -1, false);
    /* New 3DS: tiling a 640x360 frame costs ~8 ms of CPU per frame; on
     * the extra core it no longer competes with decoding and drawing */
    {
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        s_vp.convert_thread = NULL;
        if (n3ds && !s_force_sw)
            s_vp.convert_thread = threadCreate(convert_thread_func, NULL,
                                               32 * 1024, prio, 2, false);
        if (s_vp.convert_thread) log_write("CONV: on core 2");
        else s_vp.convert_thread = threadCreate(convert_thread_func, NULL,
                                                32 * 1024, prio, -1, false);
    }

    if ((!s_vp.net_thread && !s_vp.is_local) ||
        !s_vp.decode_thread || !s_vp.convert_thread) {
        snprintf(s_vp.error_msg, sizeof(s_vp.error_msg),
                 "Thread create failed (net=%p dec=%p)",
                 (void*)s_vp.net_thread, (void*)s_vp.decode_thread);
        /* Clean up any thread that DID start */
        s_vp.stop_requested = true;
        if (s_vp.net_thread) {
            threadJoin(s_vp.net_thread, U64_MAX);
            threadFree(s_vp.net_thread);
            s_vp.net_thread = NULL;
        }
        if (s_vp.decode_thread) {
            threadJoin(s_vp.decode_thread, U64_MAX);
            threadFree(s_vp.decode_thread);
            s_vp.decode_thread = NULL;
        }
        free(s_vp.demux.ring_data);
        s_vp.demux.ring_data = NULL;
        s_vp.state = VIDEO_ERROR;
        return false;
    }

    return true;
}

void video_player_stop(void)
{
    /* Guard on thread handles, not state: the decode thread sets
     * VIDEO_STOPPED at EOF while all three threads are still live. */
    if (!s_vp.net_thread && !s_vp.decode_thread && !s_vp.convert_thread)
        return;

    s_vp.stop_requested = true;

    if (s_vp.net_thread) {
        threadJoin(s_vp.net_thread, U64_MAX);
        threadFree(s_vp.net_thread);
        s_vp.net_thread = NULL;
    }
    if (s_vp.decode_thread) {
        threadJoin(s_vp.decode_thread, U64_MAX);
        threadFree(s_vp.decode_thread);
        s_vp.decode_thread = NULL;
    }
    if (s_vp.convert_thread) {
        threadJoin(s_vp.convert_thread, U64_MAX);
        threadFree(s_vp.convert_thread);
        s_vp.convert_thread = NULL;
    }

    /* All threads joined — now it is safe to free the frame queue */
    fq_cleanup(&s_vp.fq);

    ndspChnWaveBufClear(s_vp.ndsp_channel);

    /* Clean up audio decoder */
    if (s_vp.swr_ctx) {
        swr_free(&s_vp.swr_ctx);
        s_vp.swr_ctx = NULL;
    }
    if (s_vp.audio_dec_ctx) {
        avcodec_free_context(&s_vp.audio_dec_ctx);
        s_vp.audio_dec_ctx = NULL;
    }
    for (int i = 0; i < NUM_AUDIO_BUFS; i++) {
        if (s_vp.pcm_bufs[i]) {
            linearFree(s_vp.pcm_bufs[i]);
            s_vp.pcm_bufs[i] = NULL;
        }
    }

    if (s_vp.use_sw) {
        sw_cleanup(&s_vp.sw);
        memset(&s_vp.mvd, 0, sizeof(s_vp.mvd));
    } else {
        mvd_cleanup(&s_vp.mvd);
    }
    demux_cleanup(&s_vp.demux);

    if (s_vp.demux.ring_data) {
        free(s_vp.demux.ring_data);
        s_vp.demux.ring_data = NULL;
    }

    if (s_vp.tex_initialized) {
        C3D_TexDelete(&s_vp.frame_tex[0]);
        C3D_TexDelete(&s_vp.frame_tex[1]);
        if (s_vp.is_3d) {
            C3D_TexDelete(&s_vp.frame_tex_right[0]);
            C3D_TexDelete(&s_vp.frame_tex_right[1]);
        }
        /* RELAXED is sufficient (convert thread already joined) but keep
         * every cross-thread write to tex_initialized atomic for consistency */
        __atomic_store_n(&s_vp.tex_initialized, false, __ATOMIC_RELAXED);
    }
    video_player_log_memory("after stop");
    /* Don't let the next playback render a frame from the previous video */
    s_vp.frame_img.tex = NULL;
    s_vp.frame_img_right.tex = NULL;
    s_vp.is_3d = false;
    s_vp.mode_3d = VP_3D_NONE;
    s_vp.is_local = false;
    s_vp.demux.local_path = NULL;

    s_vp.state = VIDEO_STOPPED;
}

void video_player_pause(void)
{
    LightLock_Lock(&s_vp.state_lock);
    if (s_vp.state == VIDEO_PLAYING) {
        ndspChnSetPaused(s_vp.ndsp_channel, true);
        wall_clock_pause(true);
        s_vp.state = VIDEO_PAUSED;
    } else if (s_vp.state == VIDEO_PAUSED) {
        ndspChnSetPaused(s_vp.ndsp_channel, false);
        wall_clock_pause(false);
        s_vp.state = VIDEO_PLAYING;
    }
    LightLock_Unlock(&s_vp.state_lock);
}

video_status_t video_player_get_status(void)
{
    video_status_t st;
    st.state = s_vp.state;
    st.position_ticks = s_vp.position_ticks;
    st.duration_ticks = s_vp.duration_ticks;
    st.buffer_percent = s_vp.is_local ? 100
        : (s_vp.demux.ring_size > 0)
        ? (__atomic_load_n(&s_vp.demux.ring_fill, __ATOMIC_RELAXED) * 100 / s_vp.demux.ring_size) : 0;
    st.video_width = s_vp.display_width;
    st.video_height = s_vp.display_height;
    /* Compute FPS every second */
    u64 now = svcGetSystemTick();
    u64 elapsed = now - s_vp.last_fps_tick;
    if (elapsed > SYSCLOCK_ARM11) { /* 1 second */
        double sec = (double)elapsed / (double)SYSCLOCK_ARM11;
        s_vp.decode_fps = s_vp.frames_decoded / sec;
        s_vp.display_fps = s_vp.frames_displayed / sec;
        s_vp.frames_decoded = 0;
        s_vp.frames_displayed = 0;
        s_vp.last_fps_tick = now;
    }
    st.decode_fps = s_vp.decode_fps;
    st.display_fps = s_vp.display_fps;
    st.frames_decoded = s_vp.frames_decoded;
    st.frames_displayed = s_vp.frames_displayed;
    st.is_3d = s_vp.is_3d;
    snprintf(st.error_msg, sizeof(st.error_msg), "%s", s_vp.error_msg);
    return st;
}

/**
 * Per-eye draw placement for SBS content, fitted to the 400x240 top screen.
 * HSBS eyes are anamorphic half-width, so they get a 2x horizontal stretch
 * to restore aspect; FSBS eyes are already at native aspect (no stretch).
 */
static void compute_3d_draw_rect(float *x, float *y, float *sx, float *sy)
{
    float eye_stretch = (s_vp.mode_3d == VP_3D_HSBS) ? 2.0f : 1.0f;
    float logical_w = s_vp.display_width * eye_stretch;
    float logical_h = (float)s_vp.display_height;
    float scale = 400.0f / logical_w;
    if (logical_h * scale > 240.0f)
        scale = 240.0f / logical_h;
    *sx = eye_stretch * scale;
    *sy = scale;
    *x = (400.0f - s_vp.display_width * (*sx)) / 2.0f;
    *y = (240.0f - s_vp.display_height * (*sy)) / 2.0f;
}

void video_player_render_frame(void)
{
    static int render_log_count = 0;

    if (s_vp.state != VIDEO_PLAYING && s_vp.state != VIDEO_PAUSED)
        return;

    /* Init textures on first call (must be on main thread) */
    if (!s_vp.tex_initialized && s_vp.display_width > 0)
        init_frame_texture(s_vp.display_width, s_vp.display_height);

    /* Check if convert thread prepared a new texture */
    LightLock_Lock(&s_vp.tex_lock);
    if (s_vp.new_tex_ready) {
        /* Point the C2D image at the newly completed texture */
        s_vp.frame_img.tex = &s_vp.frame_tex[s_vp.tex_display_idx];
        s_vp.frame_img.subtex = &s_subtex;
        if (s_vp.is_3d) {
            s_vp.frame_img_right.tex = &s_vp.frame_tex_right[s_vp.tex_display_idx];
            s_vp.frame_img_right.subtex = &s_subtex;
        }
        s_vp.new_tex_ready = false;
        render_log_count++;
        if (render_log_count <= 3)
            log_write("RENDER: displaying tex[%d] frame#%d%s, %d ms after play",
                      s_vp.tex_display_idx, render_log_count,
                      s_vp.is_3d ? " (3D)" : "", (int)(osGetTime() - s_play_start_ms));
    }
    LightLock_Unlock(&s_vp.tex_lock);

    /* Draw the frame texture on the top screen */
    if (s_vp.tex_initialized && s_vp.frame_img.tex) {
        if (s_vp.is_3d) {
            float x, y, sx, sy;
            compute_3d_draw_rect(&x, &y, &sx, &sy);
            C2D_DrawImageAt(s_vp.frame_img, x, y, 0.5f, NULL, sx, sy);
        } else {
            /* Fit the frame to the top screen: 360p/480p shrink, 144p grows. */
            float sw = 400.0f / s_vp.display_width;
            float sh = 240.0f / s_vp.display_height;
            float sc = sw < sh ? sw : sh;
            /* Near-native frames (240p) stay pixel-exact; 144p is enlarged */
            if (sc > 1.0f && sc < 1.25f) sc = 1.0f;
            float x = (400.0f - s_vp.display_width * sc) / 2.0f;
            float y = (240.0f - s_vp.display_height * sc) / 2.0f;
            C2D_DrawImageAt(s_vp.frame_img, x, y, 0.5f, NULL, sc, sc);
        }
    }
}

void video_player_render_frame_right(void)
{
    if (!s_vp.is_3d) return;
    if (s_vp.state != VIDEO_PLAYING && s_vp.state != VIDEO_PAUSED) return;
    if (!s_vp.tex_initialized || !s_vp.frame_img_right.tex) return;

    float x, y, sx, sy;
    compute_3d_draw_rect(&x, &y, &sx, &sy);
    C2D_DrawImageAt(s_vp.frame_img_right, x, y, 0.5f, NULL, sx, sy);
}
