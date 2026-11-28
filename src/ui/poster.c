/**
 * poster.c — Background poster loading and a small poster cache
 *
 * Adapted from jellyfin-3ds album_art.c (GPLv3).
 *
 * The UI never waits for artwork. Each frame it says which thumbnails it
 * would like (the selected item first, then its neighbours). A worker
 * thread downloads and decodes the first wanted one that isn't cached,
 * over one reused HTTP connection. Items the cursor has moved past simply
 * drop out of the wanted list. The main thread uploads finished pixels to
 * a texture when it draws (GPU calls stay on the main thread).
 */

#include <3ds.h>
#include <citro2d.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>

#include "ui/poster.h"
#include "api/plex.h"
#include "util/stb_image.h"
#include "util/log.h"

#define ART_TEX_SIZE  128   /* power-of-two texture size */
#define CACHE_SLOTS   12
#define MAX_WANTS     6
#define WANT_TTL_MS   500   /* wants not refreshed for this long are ignored */

/* ── Download buffer ───────────────────────────────────────────────── */

typedef struct {
    u8    *data;
    size_t size;
    size_t capacity;
} dl_buf_t;

static size_t dl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    dl_buf_t *buf = (dl_buf_t *)userdata;
    size_t total = size * nmemb;

    if (buf->size + total >= buf->capacity) {
        size_t new_cap = (buf->capacity + total) * 2;
        if (new_cap > 512 * 1024) return 0; /* 512KB max per poster */
        u8 *new_data = realloc(buf->data, new_cap);
        if (!new_data) return 0;
        buf->data = new_data;
        buf->capacity = new_cap;
    }

    memcpy(buf->data + buf->size, ptr, total);
    buf->size += total;
    return total;
}

/* ── State ─────────────────────────────────────────────────────────── */

typedef enum { SLOT_EMPTY, SLOT_READY, SLOT_FAILED } slot_state_t;

typedef struct {
    slot_state_t state;
    char         key[PX_MAX_PATH];   /* thumb path */
    u16         *pixels;             /* decoded, waiting for upload (main thread) */
    int          w, h;
    bool         tex_init;
    bool         uploaded;
    C3D_Tex      tex;
    Tex3DS_SubTexture subtex;
    u64          last_use;
} slot_t;

typedef struct {
    char key[PX_MAX_PATH];
    char url[1024];
} want_t;

static struct {
    LightLock lock;
    bool      lock_init;
    slot_t    slots[CACHE_SLOTS];
    want_t    wants[MAX_WANTS];
    int       n_wants;
    int       n_building;            /* wants being collected this frame */
    want_t    building[MAX_WANTS];
    u64       wants_time;
    char      in_flight[PX_MAX_PATH];
    Thread    thread;
    volatile bool quit;
} s_p;

/* ── Helpers (call with lock held) ─────────────────────────────────── */

static slot_t *find_slot(const char *key)
{
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (s_p.slots[i].state != SLOT_EMPTY && strcmp(s_p.slots[i].key, key) == 0)
            return &s_p.slots[i];
    return NULL;
}

static slot_t *victim_slot(void)
{
    slot_t *best = NULL;
    for (int i = 0; i < CACHE_SLOTS; i++) {
        slot_t *sl = &s_p.slots[i];
        if (sl->state == SLOT_EMPTY) return sl;
        if (!best || sl->last_use < best->last_use) best = sl;
    }
    return best;
}

/* ── Worker ────────────────────────────────────────────────────────── */

static u16 *decode_fit(const u8 *data, size_t size, int *out_w, int *out_h)
{
    int w, h, channels;
    u8 *rgb = stbi_load_from_memory(data, (int)size, &w, &h, &channels, 3);
    if (!rgb) return NULL;

    /* Fit inside the texture (nearest-neighbour), keep width even so the
     * two-pixels-at-a-time Morton copy never straddles a row. */
    int src_w = w, src_h = h;
    float sc = 1.0f;
    if (w > ART_TEX_SIZE || h > ART_TEX_SIZE) {
        float sx = (float)ART_TEX_SIZE / w, sy = (float)ART_TEX_SIZE / h;
        sc = sx < sy ? sx : sy;
    }
    w = (int)(src_w * sc) & ~1;
    h = (int)(src_h * sc);
    if (w < 2 || h < 1) { stbi_image_free(rgb); return NULL; }

    u16 *px = malloc(w * h * 2);
    if (!px) { stbi_image_free(rgb); return NULL; }
    for (int y = 0; y < h; y++) {
        int sy = (int)(y / sc); if (sy >= src_h) sy = src_h - 1;
        for (int x = 0; x < w; x++) {
            int sx = (int)(x / sc); if (sx >= src_w) sx = src_w - 1;
            const u8 *p = rgb + (sy * src_w + sx) * 3;
            px[y * w + x] = ((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3);
        }
    }
    stbi_image_free(rgb);
    *out_w = w;
    *out_h = h;
    return px;
}

static void worker_func(void *arg)
{
    (void)arg;
    CURL *curl = curl_easy_init();   /* reused: keeps the connection open */
    px_curl_use_share(curl);
    dl_buf_t dl = { .data = NULL, .size = 0, .capacity = 0 };

    while (!s_p.quit) {
        want_t job;
        bool have = false;

        LightLock_Lock(&s_p.lock);
        if (osGetTime() - s_p.wants_time <= WANT_TTL_MS) {
            for (int i = 0; i < s_p.n_wants; i++) {
                if (!find_slot(s_p.wants[i].key)) {
                    job = s_p.wants[i];
                    snprintf(s_p.in_flight, sizeof(s_p.in_flight), "%s", job.key);
                    have = true;
                    break;
                }
            }
        }
        LightLock_Unlock(&s_p.lock);

        if (!have || !curl) {
            svcSleepThread(15000000LL);  /* 15 ms */
            continue;
        }

        u64 t0 = osGetTime();
        if (!dl.data) {
            dl.capacity = 32 * 1024;
            dl.data = malloc(dl.capacity);
        }
        dl.size = 0;
        CURLcode res = CURLE_OUT_OF_MEMORY;
        if (dl.data) {
            curl_easy_setopt(curl, CURLOPT_URL, job.url);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, dl_write_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &dl);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
            res = curl_easy_perform(curl);
        }
        u64 t1 = osGetTime();

        int w = 0, h = 0;
        u16 *px = NULL;
        if (res == CURLE_OK && dl.size > 0)
            px = decode_fit(dl.data, dl.size, &w, &h);
        /* Don't hang on to a big buffer */
        if (dl.capacity > 64 * 1024) { free(dl.data); dl.data = NULL; dl.capacity = 0; }

        LightLock_Lock(&s_p.lock);
        s_p.in_flight[0] = '\0';
        slot_t *sl = victim_slot();
        if (sl) {
            free(sl->pixels);
            sl->pixels = px;
            sl->w = w;
            sl->h = h;
            sl->uploaded = false;
            sl->state = px ? SLOT_READY : SLOT_FAILED;
            sl->last_use = osGetTime();
            snprintf(sl->key, sizeof(sl->key), "%s", job.key);
            px = NULL;
        }
        LightLock_Unlock(&s_p.lock);
        free(px);

        if (res != CURLE_OK)
            log_write("ART: download failed (%s)", curl_easy_strerror(res));
        else
            log_write("ART: %dx%d in %d ms (+%d ms decode)", w, h,
                      (int)(t1 - t0), (int)(osGetTime() - t1));
    }

    free(dl.data);
    if (curl) curl_easy_cleanup(curl);
}

static void ensure_started(void)
{
    if (!s_p.lock_init) {
        LightLock_Init(&s_p.lock);
        s_p.lock_init = true;
    }
    if (s_p.thread) return;
    s_p.quit = false;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    /* Slightly lower priority than the UI so drawing never stalls */
    s_p.thread = threadCreate(worker_func, NULL, 128 * 1024,
                              prio + 1 > 0x3F ? 0x3F : prio + 1, -1, false);
    if (!s_p.thread) log_write("ART: worker thread failed to start");
}

/* ── Morton tiling for art texture ─────────────────────────────────── */

static void upload_rgb565_art(C3D_Tex *tex, const u16 *pixels, int w, int h)
{
    u8 *tex_data = (u8 *)tex->data;
    int tex_w = ART_TEX_SIZE;

    /* Precomputed Morton offset tables — values × pixel_size(2) */
    static int inc_x[ART_TEX_SIZE];
    static int inc_y[ART_TEX_SIZE];
    static bool tables_built = false;
    const int ps = 2; /* BGR565 = 2 bytes/pixel */

    if (!tables_built) {
        for (int i = 0; i + 3 < ART_TEX_SIZE; i += 4) {
            inc_x[i]     = 4 * ps;
            inc_x[i + 1] = 12 * ps;
            inc_x[i + 2] = 4 * ps;
            inc_x[i + 3] = 44 * ps;
        }
        for (int i = 0; i + 7 < ART_TEX_SIZE; i += 8) {
            inc_y[i]     = 2 * ps;
            inc_y[i + 1] = 6 * ps;
            inc_y[i + 2] = 2 * ps;
            inc_y[i + 3] = 22 * ps;
            inc_y[i + 4] = 2 * ps;
            inc_y[i + 5] = 6 * ps;
            inc_y[i + 6] = 2 * ps;
            inc_y[i + 7] = (tex_w * 8 - 42) * ps;
        }
        tables_built = true;
    }

    int dst_row = 0, y_count = 0;
    for (int y = 0; y < h && y < ART_TEX_SIZE; y++) {
        const u8 *row = (const u8 *)(pixels + y * w);
        int dst_pos = dst_row, x_count = 0;
        for (int x = 0; x < w && x_count < 64; x += 2) {
            *(u32 *)(tex_data + dst_pos) = *(const u32 *)(row + x * 2);
            dst_pos += inc_x[x_count++];
        }
        dst_row += inc_y[y_count++];
    }

    C3D_TexFlush(tex);
}

/* ── Public API ────────────────────────────────────────────────────── */

void poster_wants_begin(void)
{
    ensure_started();
    s_p.n_building = 0;
}

void poster_want(const px_session_t *session, const char *thumb)
{
    if (!thumb || !thumb[0] || s_p.n_building >= MAX_WANTS) return;
    for (int i = 0; i < s_p.n_building; i++)
        if (strcmp(s_p.building[i].key, thumb) == 0) return;

    want_t *w = &s_p.building[s_p.n_building];
    snprintf(w->key, sizeof(w->key), "%s", thumb);
    w->url[0] = '\0';
    /* Reuse the URL from last frame's list instead of rebuilding it */
    LightLock_Lock(&s_p.lock);
    bool cached = find_slot(thumb) != NULL;
    for (int i = 0; i < s_p.n_wants && !w->url[0]; i++)
        if (strcmp(s_p.wants[i].key, thumb) == 0)
            memcpy(w->url, s_p.wants[i].url, sizeof(w->url));
    LightLock_Unlock(&s_p.lock);
    if (cached) return;  /* nothing to fetch */
    if (!w->url[0])
        px_image_url(session, thumb, ART_TEX_SIZE, ART_TEX_SIZE, w->url, sizeof(w->url));
    s_p.n_building++;
}

void poster_wants_end(void)
{
    LightLock_Lock(&s_p.lock);
    memcpy(s_p.wants, s_p.building, sizeof(want_t) * s_p.n_building);
    s_p.n_wants = s_p.n_building;
    s_p.wants_time = osGetTime();
    LightLock_Unlock(&s_p.lock);
}

bool poster_draw(const char *thumb, float x, float y, float size)
{
    if (!thumb || !thumb[0] || !s_p.lock_init) return false;

    LightLock_Lock(&s_p.lock);
    slot_t *sl = find_slot(thumb);
    if (!sl || sl->state != SLOT_READY) {
        LightLock_Unlock(&s_p.lock);
        return false;
    }
    sl->last_use = osGetTime();
    if (!sl->uploaded && sl->pixels) {
        if (!sl->tex_init) {
            if (!C3D_TexInit(&sl->tex, ART_TEX_SIZE, ART_TEX_SIZE, GPU_RGB565)) {
                LightLock_Unlock(&s_p.lock);
                return false;
            }
            C3D_TexSetFilter(&sl->tex, GPU_LINEAR, GPU_LINEAR);
            sl->tex_init = true;
        }
        memset(sl->tex.data, 0, ART_TEX_SIZE * ART_TEX_SIZE * 2);
        upload_rgb565_art(&sl->tex, sl->pixels, sl->w, sl->h);
        free(sl->pixels);
        sl->pixels = NULL;
        sl->uploaded = true;
        sl->subtex.width = (u16)sl->w;
        sl->subtex.height = (u16)sl->h;
        sl->subtex.left = 0.0f;
        sl->subtex.top = 1.0f;
        sl->subtex.right = (float)sl->w / ART_TEX_SIZE;
        sl->subtex.bottom = 1.0f - ((float)sl->h / ART_TEX_SIZE);
    }
    if (!sl->uploaded) {
        LightLock_Unlock(&s_p.lock);
        return false;
    }
    C2D_Image img = { .tex = &sl->tex, .subtex = &sl->subtex };
    float scale = size / (float)sl->w;
    float scale_y = size / (float)sl->h;
    if (scale_y < scale) scale = scale_y; /* fit within box */
    float draw_x = x + (size - sl->w * scale) / 2.0f;
    float draw_y = y + (size - sl->h * scale) / 2.0f;
    LightLock_Unlock(&s_p.lock);

    C2D_DrawImageAt(img, draw_x, draw_y, 0.5f, NULL, scale, scale);
    return true;
}

void poster_cleanup(void)
{
    if (s_p.thread) {
        s_p.quit = true;
        threadJoin(s_p.thread, U64_MAX);
        threadFree(s_p.thread);
        s_p.thread = NULL;
    }
    for (int i = 0; i < CACHE_SLOTS; i++) {
        slot_t *sl = &s_p.slots[i];
        free(sl->pixels);
        sl->pixels = NULL;
        if (sl->tex_init) C3D_TexDelete(&sl->tex);
        sl->tex_init = false;
        sl->uploaded = false;
        sl->state = SLOT_EMPTY;
    }
    s_p.n_wants = 0;
}
