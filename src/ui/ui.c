/**
 * ui.c - Dual-screen UI for Plex 3DS
 *
 * Flow: sign in (plex.tv/link code) -> pick server -> libraries ->
 * browse -> play. Rendering helpers and the player screen follow the
 * jellyfin-3ds layout (GPLv3); the Plex flow is new.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <3ds.h>
#include <citro2d.h>

#include "ui/ui.h"
#include "ui/poster.h"
#include "api/plex.h"
#include "video/video_player.h"
#include "util/config.h"
#include "util/log.h"

extern app_config_t g_config;

/* ── Layout ────────────────────────────────────────────────────────── */

#define HEADER_H     26
#define FOOTER_H     18
#define ROW_H        34
#define LIST_TOP     HEADER_H
#define VISIBLE_ROWS ((BOT_H - HEADER_H - FOOTER_H) / ROW_H)   /* 5 */
#define MAX_DEPTH    8

/* ── Render state ──────────────────────────────────────────────────── */

static C3D_RenderTarget *s_top, *s_bottom;
static C2D_TextBuf s_text;

/* ── UI state ──────────────────────────────────────────────────────── */

static struct {
    ui_view_t view;
    ui_view_t return_view;           /* where B goes from player/settings */

    /* Generic list (home / browse) */
    px_item_list_t list;
    int sel, scroll;

    /* Browse breadcrumbs: the parent item at each depth */
    px_item_t stack[MAX_DEPTH];
    int depth;
    bool in_search;                  /* list holds search results */
    bool in_on_deck;                 /* list holds Continue Watching */

    /* Servers */
    px_server_list_t servers;
    int server_sel, server_scroll;

    /* Sign-in */
    char pin_code[16];
    int64_t pin_id;
    u64 pin_next_poll_ms;
    u64 pin_created_ms;
    char status[160];                /* status / error line */

    /* Poster: load after the selection rests for a moment */
    int poster_idle_frames;
    char poster_for[PX_MAX_PATH];

    /* Playback */
    px_item_t now_playing;
    int playing_index;               /* index in list, for auto-advance */
    char transcode_session[48];
    char play_id[48];                /* one watch of an item, kept across seeks */
    bool bottom_hidden;
    bool user_stopped;
    u64 last_timeline_ms;
    bool was_paused;
    int64_t seek_target_ms;          /* pending seek, -1 = none */
    u64 seek_last_press_ms;

    /* Settings */
    int set_sel;

    /* Touch */
    bool touch_down;
    int touch_start_y, touch_last_y;
    bool touch_dragged;
} ui;

/* ── Drawing helpers ───────────────────────────────────────────────── */

static u32 rgba(u32 hex)
{
    return C2D_Color32((hex >> 24) & 0xFF, (hex >> 16) & 0xFF,
                       (hex >> 8) & 0xFF, hex & 0xFF);
}

static void rect(float x, float y, float w, float h, u32 color)
{
    C2D_DrawRectSolid(x, y, 0.0f, w, h, rgba(color));
}

static C2D_TextBuf s_measure;   /* scratch buffer for width checks */

static float text_width(const char *str, float size)
{
    C2D_Text t;
    C2D_TextBufClear(s_measure);
    C2D_TextParse(&t, s_measure, str);
    float w = 0, h = 0;
    C2D_TextGetDimensions(&t, size, size, &w, &h);
    return w;
}

/** Draw text, cut with "..." so it fits max_w pixels (0 = no limit). */
static void text(float x, float y, float size, u32 color, float max_w, const char *str)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", str ? str : "");
    if (max_w > 0) {
        float w = text_width(buf, size);
        if (w > max_w) {
            int full = (int)strlen(buf);
            int len = (int)(full * (max_w / w));   /* proportional first guess */
            if (len > full - 1) len = full - 1;
            for (;;) {
                while (len > 1 && (buf[len] & 0xC0) == 0x80) len--; /* UTF-8 boundary */
                char tmp[260];
                memcpy(tmp, buf, len);
                memcpy(tmp + len, "...", 4);
                if (len <= 1 || text_width(tmp, size) <= max_w) {
                    memcpy(buf, tmp, len + 4);
                    break;
                }
                len -= 2;
                if (len < 1) len = 1;
            }
        }
    }
    C2D_Text t;
    C2D_TextParse(&t, s_text, buf);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, size, size, rgba(color));
}

/**
 * Draw a line that may be too long for max_w: it pauses, scrolls left one
 * character at a time until the end is visible, pauses, and starts over.
 * Used for status / error messages so the whole text can be read.
 */
static void scroll_text(float x, float y, float size, u32 color, float max_w, const char *str)
{
    static char last[256];
    static int max_start;
    static u64 since;
    if (!str) return;
    if (strncmp(last, str, sizeof(last) - 1) != 0) {
        snprintf(last, sizeof(last), "%s", str);
        since = osGetTime();
        /* Smallest start offset at which the rest of the text fits */
        int n = (int)strlen(last);
        max_start = 0;
        while (max_start < n && text_width(last + max_start, size) > max_w) {
            max_start++;
            while (max_start < n && (last[max_start] & 0xC0) == 0x80) max_start++;
        }
    }
    if (max_start == 0) { text(x, y, size, color, max_w, last); return; }

    const u64 pause = 1500, step = 110;
    u64 cycle = pause + (u64)max_start * step + pause;
    u64 t = (osGetTime() - since) % cycle;
    int start = 0;
    if (t >= pause) {
        start = (int)((t - pause) / step);
        if (start > max_start) start = max_start;
    }
    while (start > 0 && (last[start] & 0xC0) == 0x80) start--;
    text(x, y, size, color, max_w, last + start);
}

static void text_center(float y, float size, u32 color, float screen_w, const char *str)
{
    C2D_Text t;
    C2D_TextParse(&t, s_text, str);
    float w = 0, h = 0;
    C2D_TextGetDimensions(&t, size, size, &w, &h);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, (screen_w - w) / 2.0f, y, 0.5f, size, size, rgba(color));
}

static void fmt_ms(int64_t ms, char *out, int n)
{
    int s = (int)(ms / 1000);
    if (s >= 3600) snprintf(out, n, "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else           snprintf(out, n, "%d:%02d", s / 60, s % 60);
}

static void header(const char *title, const char *right)
{
    rect(0, 0, BOT_W, HEADER_H, COLOR_CARD);
    text(8, 5, 0.55f, COLOR_ACCENT, 230, title);
    if (right) text(240, 7, 0.42f, COLOR_TEXT_DIM, 76, right);
}

static void footer(const char *hint)
{
    rect(0, BOT_H - FOOTER_H, BOT_W, FOOTER_H, COLOR_CARD);
    text(6, BOT_H - FOOTER_H + 3, 0.4f, COLOR_TEXT_DIM, BOT_W - 12, hint);
}

/** Draw one frame with a message on the bottom screen (before a blocking call). */
static void busy(const char *msg)
{
    C2D_TextBufClear(s_text);
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_TargetClear(s_bottom, rgba(COLOR_BG));
    C2D_SceneBegin(s_bottom);
    text_center(110, 0.6f, COLOR_ACCENT, BOT_W, msg);
    C3D_FrameEnd(0);
}

static void set_status(const char *prefix)
{
    snprintf(ui.status, sizeof(ui.status), "%s%s%s", prefix,
             px_last_error()[0] ? ": " : "", px_last_error());
}

/* ── List helpers ──────────────────────────────────────────────────── */

static void list_move(int *sel, int *scroll, int count, int delta)
{
    if (count <= 0) { *sel = 0; *scroll = 0; return; }
    *sel += delta;
    if (*sel < 0) *sel = 0;
    if (*sel >= count) *sel = count - 1;
    if (*sel < *scroll) *scroll = *sel;
    if (*sel >= *scroll + VISIBLE_ROWS) *scroll = *sel - VISIBLE_ROWS + 1;
}

/** Touch: drag scrolls, a tap on a row selects it; tapping the selected
 * row again returns true ("activate"). */
static bool list_touch(int *sel, int *scroll, int count, u32 kdown, u32 kheld,
                       touchPosition t)
{
    bool activate = false;
    if (kdown & KEY_TOUCH) {
        ui.touch_down = true;
        ui.touch_start_y = ui.touch_last_y = t.py;
        ui.touch_dragged = false;
    } else if ((kheld & KEY_TOUCH) && ui.touch_down) {
        int dy = t.py - ui.touch_last_y;
        if (abs(t.py - ui.touch_start_y) > 8) ui.touch_dragged = true;
        if (ui.touch_dragged && abs(dy) >= ROW_H / 2) {
            int rows = -dy / (ROW_H / 2) / 2;
            if (rows == 0) rows = dy < 0 ? 1 : -1;
            *scroll += rows;
            int max_scroll = count - VISIBLE_ROWS;
            if (max_scroll < 0) max_scroll = 0;
            if (*scroll < 0) *scroll = 0;
            if (*scroll > max_scroll) *scroll = max_scroll;
            ui.touch_last_y = t.py;
        }
    } else if (ui.touch_down && !(kheld & KEY_TOUCH)) {
        ui.touch_down = false;
        if (!ui.touch_dragged) {
            int y = ui.touch_start_y - LIST_TOP;
            if (y >= 0 && ui.touch_start_y < BOT_H - FOOTER_H) {
                int idx = *scroll + y / ROW_H;
                if (idx < count) {
                    if (idx == *sel) activate = true;
                    *sel = idx;
                }
            }
        }
    }
    return activate;
}

static void item_line2(const px_item_t *it, char *out, int n)
{
    char dur[16] = "";
    if (it->duration_ms > 0) fmt_ms(it->duration_ms, dur, sizeof(dur));
    switch (it->type) {
    case PX_ITEM_SECTION: snprintf(out, n, "%s", it->subtitle); break;
    case PX_ITEM_MOVIE:
        if (it->year) snprintf(out, n, "%d  %s", it->year, dur);
        else snprintf(out, n, "%s", dur);
        break;
    case PX_ITEM_SHOW:    snprintf(out, n, "TV show%s%s", it->year ? "  " : "", it->year ? "" : "");
        if (it->year) snprintf(out, n, "TV show  %d", it->year);
        break;
    case PX_ITEM_SEASON:  snprintf(out, n, "%s", it->subtitle); break;
    case PX_ITEM_EPISODE:
        if (it->subtitle[0])
            snprintf(out, n, "%s  S%dE%d  %s", it->subtitle, it->parent_index, it->index, dur);
        else
            snprintf(out, n, "Episode %d  %s", it->index, dur);
        break;
    default: snprintf(out, n, "%s", dur); break;
    }
}

static void draw_item_list(const px_item_list_t *l, int sel, int scroll)
{
    for (int r = 0; r < VISIBLE_ROWS; r++) {
        int i = scroll + r;
        if (i >= l->count) break;
        const px_item_t *it = &l->items[i];
        float y = LIST_TOP + r * ROW_H;
        if (i == sel) rect(0, y, BOT_W, ROW_H, COLOR_HIGHLIGHT);

        char title[160];
        if (it->type == PX_ITEM_EPISODE && it->index > 0 && !ui.in_on_deck && !ui.in_search)
            snprintf(title, sizeof(title), "%d. %s", it->index, it->title);
        else
            snprintf(title, sizeof(title), "%s", it->title);
        text(10, y + 3, 0.5f, COLOR_TEXT, BOT_W - 40, title);

        char line2[160];
        item_line2(it, line2, sizeof(line2));
        text(10, y + 18, 0.4f, COLOR_TEXT_DIM, BOT_W - 40, line2);

        if (px_item_is_container(it))
            text(BOT_W - 18, y + 9, 0.5f, COLOR_TEXT_DIM, 0, ">");
        else if (it->view_offset_ms > 0)
            rect(BOT_W - 16, y + 14, 6, 6, COLOR_ACCENT);   /* in progress */
        else if (!it->watched && px_item_is_playable(it))
            rect(BOT_W - 16, y + 14, 6, 6, COLOR_TEXT_DIM); /* unwatched */
    }
    if (l->count == 0)
        text_center(100, 0.5f, COLOR_TEXT_DIM, BOT_W, "Nothing here");
}

/* ── Navigation ────────────────────────────────────────────────────── */

static void reset_list_cursor(void)
{
    ui.sel = ui.scroll = 0;
    ui.poster_idle_frames = 0;
}

static void load_home(px_session_t *s)
{
    busy("Loading libraries...");
    ui.depth = 0;
    ui.in_search = ui.in_on_deck = false;
    /* ~31 KB: static, never on the 32 KB default main-thread stack */
    static px_item_list_t sections;
    if (!px_get_sections(s, &sections)) {
        set_status("Could not load libraries");
        memset(&ui.list, 0, sizeof(ui.list));
    } else {
        /* Row 0 is a pseudo-item for Continue Watching */
        memset(&ui.list, 0, sizeof(ui.list));
        px_item_t *cw = &ui.list.items[0];
        cw->type = PX_ITEM_SECTION;
        snprintf(cw->key, sizeof(cw->key), "__ondeck__");
        snprintf(cw->title, sizeof(cw->title), "Continue Watching");
        snprintf(cw->subtitle, sizeof(cw->subtitle), "On Deck");
        int n = sections.count;
        if (n > PX_MAX_ITEMS - 1) n = PX_MAX_ITEMS - 1;
        memcpy(&ui.list.items[1], sections.items, n * sizeof(px_item_t));
        ui.list.count = ui.list.total_count = n + 1;
        ui.status[0] = '\0';
    }
    ui.view = VIEW_HOME;
    reset_list_cursor();
}

static void load_children(px_session_t *s, int start)
{
    busy("Loading...");
    const px_item_t *parent = &ui.stack[ui.depth - 1];
    if (strcmp(parent->key, "__ondeck__") == 0) {
        ui.in_on_deck = true;
        if (!px_get_on_deck(s, &ui.list)) set_status("Could not load");
    } else {
        ui.in_on_deck = false;
        if (!px_get_children(s, parent, start, PX_MAX_ITEMS, &ui.list))
            set_status("Could not load");
    }
    reset_list_cursor();
}

static void navigate_into(px_session_t *s, const px_item_t *it)
{
    if (ui.depth >= MAX_DEPTH) return;
    ui.stack[ui.depth++] = *it;
    ui.in_search = false;
    ui.view = VIEW_BROWSE;
    load_children(s, 0);
}

static void navigate_back(px_session_t *s)
{
    if (ui.in_search || ui.depth <= 1) {
        load_home(s);
        return;
    }
    ui.depth--;
    load_children(s, 0);
}

/* ── Playback ──────────────────────────────────────────────────────── */

static void stop_playback(const px_session_t *s, bool report)
{
    video_status_t vs = video_player_get_status();
    video_player_stop();
    if (ui.transcode_session[0]) {
        if (report)
            px_report_timeline(s, &ui.now_playing, PX_STATE_STOPPED,
                               vs.position_ticks / 10000, ui.transcode_session);
        px_stop_transcode(s, ui.transcode_session);
        ui.transcode_session[0] = '\0';
    }
    if (report) {
        ui.play_id[0] = '\0';
        px_set_playback_session(NULL);
    }
}

static bool start_playback(const px_session_t *s, const px_item_t *it, int index,
                           int64_t offset_ms)
{
    bool software = video_player_uses_software();
    busy("Asking Plex to transcode...");
    /* Every start gets a fresh transcode session id. Reusing the id on
     * seek raced with the stop of the old transcode: Plex tore down the
     * new one (dashboard lost it) or served segments from both, which
     * the decoder couldn't read. Stopping the old one first frees its
     * slot, and 4010 (limit reached) is retried. */
    bool is_seek = ui.view == VIEW_PLAYER && ui.play_id[0] &&
                   strcmp(ui.now_playing.key, it->key) == 0;
    /* A seek continues the same watch; anything else ends the old one */
    stop_playback(s, !is_seek && ui.view == VIEW_PLAYER);
    ui.transcode_session[0] = '\0';
    ui.seek_target_ms = -1;
    if (!is_seek) {
        snprintf(ui.play_id, sizeof(ui.play_id), "3ds-p%08lx%04lx",
                 (unsigned long)(svcGetSystemTick() & 0xFFFFFFFF),
                 (unsigned long)(rand() & 0xFFFF));
        px_set_playback_session(ui.play_id);
    }

    /* The CPU decoder can't keep up with more than 240p (Old 3DS) */
    int qi = g_config.quality;
    if (software && qi > 1) qi = 1;
    const quality_t *q = quality_get(qi);
    px_stream_opts_t opts = {
        .max_width = q->width, .max_height = q->height,
        .video_kbps = (software && g_config.video_kbps > q->default_kbps) ? q->default_kbps : g_config.video_kbps,
        .audio_kbps = g_config.audio_kbps,
        .burn_subtitles = g_config.burn_subtitles,
    };
    char *url = malloc(PX_URL_BUF + PX_MAX_URL);
    if (!url) return false;
    u64 t_req = osGetTime();
    bool ok = px_build_stream_url(s, it, offset_ms, &opts, url, PX_URL_BUF + PX_MAX_URL,
                                  ui.transcode_session, sizeof(ui.transcode_session));
    log_write("PERF: Plex transcode request took %d ms", (int)(osGetTime() - t_req));
    if (ok) {
        video_player_set_format("mpegts");
        ok = video_player_play(url, it->duration_ms * 10000LL, offset_ms * 10000LL,
                               VP_3D_NONE);
    }
    free(url);
    if (!ok) {
        ui.transcode_session[0] = '\0';
        const char *why = px_last_error();
        snprintf(ui.status, sizeof(ui.status), "Could not start playback%s%s",
                 (why && why[0]) ? ": " : "", (why && why[0]) ? why : "");
        /* A failed seek leaves nothing playing: go back to the list */
        if (ui.view == VIEW_PLAYER) ui.view = ui.return_view;
        return false;
    }

    ui.now_playing = *it;
    ui.playing_index = index;
    ui.user_stopped = false;
    ui.bottom_hidden = false;
    ui.was_paused = false;
    ui.last_timeline_ms = osGetTime();
    px_report_timeline(s, it, PX_STATE_PLAYING, offset_ms, ui.transcode_session);
    if (ui.view != VIEW_PLAYER) ui.return_view = ui.view;
    ui.view = VIEW_PLAYER;
    ui.status[0] = '\0';
    return true;
}

void ui_shutdown_playback(const px_session_t *session)
{
    stop_playback(session, true);
}

/* ── Sign-in ───────────────────────────────────────────────────────── */

static void new_pin(px_session_t *s)
{
    busy("Getting a code from plex.tv...");
    ui.pin_code[0] = '\0';
    if (px_pin_create(s, ui.pin_code, sizeof(ui.pin_code), &ui.pin_id)) {
        ui.pin_created_ms = osGetTime();
        ui.pin_next_poll_ms = osGetTime() + 3000;
        ui.status[0] = '\0';
    } else {
        set_status("Could not reach plex.tv");
    }
}

static void load_servers(px_session_t *s)
{
    busy("Finding your Plex servers...");
    if (!px_get_servers(s, &ui.servers)) set_status("Could not list servers");
    else if (ui.servers.count == 0)
        snprintf(ui.status, sizeof(ui.status), "No servers on this Plex account.");
    else ui.status[0] = '\0';
    ui.server_sel = ui.server_scroll = 0;
    ui.view = VIEW_SERVERS;
}

static void go_signin(px_session_t *s)
{
    ui.view = VIEW_SIGNIN;
    new_pin(s);
}

static void sign_out(px_session_t *s)
{
    stop_playback(s, true);
    px_sign_out(s);
    config_from_session(&g_config, s);
    config_save(&g_config);
    go_signin(s);
}

/* ── Lifecycle ─────────────────────────────────────────────────────── */

/* ── Bottom screen backlight ────────────────────────────────────────
 * Hiding the bottom screen during playback (D-pad Down) also switches
 * its backlight off, like some emulators do. It comes back on with
 * D-pad Up / a touch, when playback ends, and whenever the app is left
 * (HOME, sleep, exit), so it can never stay dark outside the player. */
static bool s_lcd_ok;
static int  s_backlight_off = -1;   /* -1 unknown, 0 on, 1 off */
static aptHookCookie s_apt_cookie;

static void backlight_set_off(bool off)
{
    if (!s_lcd_ok || s_backlight_off == (int)off) return;
    if (off) GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
    else     GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM);
    s_backlight_off = off;
}

static void apt_hook(APT_HookType hook, void *param)
{
    (void)param;
    if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP || hook == APTHOOK_ONEXIT) {
        backlight_set_off(false);
    } else if (hook == APTHOOK_ONRESTORE || hook == APTHOOK_ONWAKEUP) {
        s_backlight_off = -1;   /* the system may have changed it; re-apply */
    }
}

bool ui_init(void)
{
    s_lcd_ok = R_SUCCEEDED(gspLcdInit());
    if (s_lcd_ok) aptHook(&s_apt_cookie, apt_hook, NULL);
    s_top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    s_bottom = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    s_text = C2D_TextBufNew(4096);
    s_measure = C2D_TextBufNew(512);
    memset(&ui, 0, sizeof(ui));
    ui.seek_target_ms = -1;
    return s_top && s_bottom && s_text && s_measure;
}

void ui_cleanup(void)
{
    backlight_set_off(false);
    if (s_lcd_ok) {
        aptUnhook(&s_apt_cookie);
        gspLcdExit();
        s_lcd_ok = false;
    }
    poster_cleanup();
    if (s_text) C2D_TextBufDelete(s_text);
    if (s_measure) C2D_TextBufDelete(s_measure);
    s_text = s_measure = NULL;
}

void ui_start(px_session_t *s)
{
    if (!s->signed_in) { go_signin(s); return; }

    busy("Signing in...");
    if (!px_validate_user(s) && !s->signed_in) {
        /* 401: token revoked */
        go_signin(s);
        return;
    }
    if (s->has_server) {
        busy("Connecting to server...");
        px_set_preferred_server(s->server_id);
        /* A saved remote address (plex.direct on the public IP) still works
         * at home, but it loops out through the router, so Plex sees the
         * router's IP and treats the 3DS as remote. Look the server up
         * again so the LAN address wins when it answers. */
        px_set_probe_only_preferred(true);
        bool listed = !s->server_local && px_get_servers(s, &ui.servers);
        px_set_probe_only_preferred(false);
        if (listed) {
            for (int i = 0; i < ui.servers.count; i++) {
                if (strcmp(ui.servers.servers[i].client_id, s->server_id) != 0) continue;
                if (px_select_server(s, &ui.servers.servers[i])) {
                    log_write("UI: reconnected, local=%d", s->server_local ? 1 : 0);
                    config_from_session(&g_config, s);
                    config_save(&g_config);
                    load_home(s);
                    return;
                }
                break;
            }
        }
        if (px_ping_server(s)) { load_home(s); return; }
        /* Saved address no longer answers (new IP, away from home...):
         * fall back to the server list, which re-discovers connections. */
        log_write("UI: saved server unreachable, showing server list");
    }
    load_servers(s);
}

/* ── Settings ──────────────────────────────────────────────────────── */

enum { SET_QUALITY, SET_VIDEO, SET_AUDIO, SET_SUBS, SET_AUTONEXT, SET_OLD3DS, SET_SERVER, SET_SIGNOUT, SET_COUNT };
static const int k_video_rates[] = {300, 500, 600, 800, 1000, 1200, 1500, 2000};
static const int k_audio_rates[] = {96, 128, 192};

static int cycle(const int *arr, int n, int cur)
{
    for (int i = 0; i < n; i++) if (arr[i] == cur) return arr[(i + 1) % n];
    return arr[0];
}

/* ── Update ────────────────────────────────────────────────────────── */

void ui_update(px_session_t *s, u32 kdown, u32 kheld, touchPosition touch)
{
    backlight_set_off(ui.view == VIEW_PLAYER && ui.bottom_hidden);
    switch (ui.view) {

    case VIEW_SIGNIN: {
        if (kdown & KEY_X) new_pin(s);
        if (ui.pin_code[0] && osGetTime() >= ui.pin_next_poll_ms) {
            ui.pin_next_poll_ms = osGetTime() + 3000;
            px_pin_status_t st = px_pin_poll(s, ui.pin_id);
            if (st == PX_PIN_LINKED) {
                config_from_session(&g_config, s);
                config_save(&g_config);
                load_servers(s);
            } else if (st == PX_PIN_EXPIRED) {
                new_pin(s);
            }
        }
        if (!ui.pin_code[0] && (kdown & KEY_A)) new_pin(s);
        break;
    }

    case VIEW_SERVERS: {
        int n = ui.servers.count;
        if (kdown & KEY_DUP)   list_move(&ui.server_sel, &ui.server_scroll, n, -1);
        if (kdown & KEY_DDOWN) list_move(&ui.server_sel, &ui.server_scroll, n, 1);
        bool act = list_touch(&ui.server_sel, &ui.server_scroll, n, kdown, kheld, touch);
        if ((act || (kdown & KEY_A)) && n > 0) {
            const px_server_t *srv = &ui.servers.servers[ui.server_sel];
            char msg[160];
            snprintf(msg, sizeof(msg), "Connecting to %s...", srv->name);
            busy(msg);
            if (px_select_server(s, srv)) {
                config_from_session(&g_config, s);
                config_save(&g_config);
                load_home(s);
            } else {
                set_status("Connection failed");
            }
        }
        if (kdown & KEY_Y) load_servers(s);
        if ((kdown & KEY_B) && s->has_server) load_home(s);
        if (kdown & KEY_SELECT) sign_out(s);
        break;
    }

    case VIEW_HOME:
    case VIEW_BROWSE: {
        int n = ui.list.count;
        int old_sel = ui.sel;
        if (kdown & KEY_DUP)    list_move(&ui.sel, &ui.scroll, n, -1);
        if (kdown & KEY_DDOWN)  list_move(&ui.sel, &ui.scroll, n, 1);
        if (kdown & KEY_DLEFT)  list_move(&ui.sel, &ui.scroll, n, -VISIBLE_ROWS);
        if (kdown & KEY_DRIGHT) list_move(&ui.sel, &ui.scroll, n, VISIBLE_ROWS);
        bool act = list_touch(&ui.sel, &ui.scroll, n, kdown, kheld, touch);
        if (ui.sel != old_sel) ui.poster_idle_frames = 0;

        /* Pages beyond the first 50 items */
        if (ui.view == VIEW_BROWSE && !ui.in_search && !ui.in_on_deck) {
            if ((kdown & KEY_R) && ui.list.start_index + PX_MAX_ITEMS < ui.list.total_count)
                load_children(s, ui.list.start_index + PX_MAX_ITEMS);
            if ((kdown & KEY_L) && ui.list.start_index > 0) {
                int start = ui.list.start_index - PX_MAX_ITEMS;
                load_children(s, start < 0 ? 0 : start);
            }
        }

        if ((act || (kdown & (KEY_A | KEY_Y))) && n > 0) {
            px_item_t it = ui.list.items[ui.sel];
            if (px_item_is_container(&it)) {
                if (act || (kdown & KEY_A)) navigate_into(s, &it);
            } else if (px_item_is_playable(&it)) {
                /* A resumes, Y starts over */
                int64_t from = (kdown & KEY_Y) ? 0 : it.view_offset_ms;
                start_playback(s, &it, ui.sel, from);
            }
        }
        if ((kdown & KEY_B) && ui.view == VIEW_BROWSE) navigate_back(s);
        if (kdown & KEY_X) {
            ui.return_view = ui.view;
            ui.view = VIEW_SETTINGS;
            ui.set_sel = 0;
        }
        if (kdown & KEY_SELECT) {
            SwkbdState kb;
            char q[96] = {0};
            swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof(q) - 1);
            swkbdSetHintText(&kb, "Search movies and shows");
            if (swkbdInputText(&kb, q, sizeof(q)) == SWKBD_BUTTON_CONFIRM && q[0]) {
                busy("Searching...");
                if (px_search(s, q, &ui.list)) {
                    ui.in_search = true;
                    ui.in_on_deck = false;
                    ui.view = VIEW_BROWSE;
                    reset_list_cursor();
                } else {
                    set_status("Search failed");
                }
            }
        }
        break;
    }

    case VIEW_PLAYER: {
        video_status_t vs = video_player_get_status();

        if (vs.state == VIDEO_ERROR) {
            if (kdown) {
                stop_playback(s, true);
                ui.view = ui.return_view;
            }
            break;
        }

        /* Progress reports every 10 s, and on pause/resume */
        bool paused = (vs.state == VIDEO_PAUSED);
        if (vs.state == VIDEO_PLAYING || vs.state == VIDEO_PAUSED) {
            if (osGetTime() - ui.last_timeline_ms > 10000 || paused != ui.was_paused) {
                ui.last_timeline_ms = osGetTime();
                ui.was_paused = paused;
                px_report_timeline(s, &ui.now_playing,
                                   paused ? PX_STATE_PAUSED : PX_STATE_PLAYING,
                                   vs.position_ticks / 10000, ui.transcode_session);
            }
        }

        if (ui.bottom_hidden) {
            if (kdown & (KEY_DUP | KEY_TOUCH)) ui.bottom_hidden = false;
            if (kdown & KEY_A) video_player_pause();
        } else {
            if (kdown & KEY_DDOWN) ui.bottom_hidden = true;
            if (kdown & KEY_A) video_player_pause();
            if (kdown & (KEY_L | KEY_R | KEY_ZL | KEY_ZR)) {
                int64_t step = (kdown & (KEY_ZL | KEY_ZR)) ? 300000 : 30000;
                if (kdown & (KEY_L | KEY_ZL)) step = -step;
                /* Presses add up; the seek happens once they stop */
                int64_t base = ui.seek_target_ms >= 0 ? ui.seek_target_ms
                                                      : vs.position_ticks / 10000;
                int64_t pos = base + step;
                if (pos < 0) pos = 0;
                if (ui.now_playing.duration_ms > 0 && pos > ui.now_playing.duration_ms - 10000)
                    pos = ui.now_playing.duration_ms - 10000;
                ui.seek_target_ms = pos;
                ui.seek_last_press_ms = osGetTime();
            }
            if (kdown & (KEY_B | KEY_X)) {
                ui.seek_target_ms = -1;
                ui.user_stopped = true;
                stop_playback(s, true);
                ui.view = ui.return_view;
                /* refresh resume markers */
                if (ui.view == VIEW_BROWSE && !ui.in_search) load_children(s, ui.list.start_index);
            }
        }

        /* Plex seeks by starting a new transcode at the offset */
        if (ui.seek_target_ms >= 0 && ui.view == VIEW_PLAYER &&
            osGetTime() - ui.seek_last_press_ms > 700) {
            int64_t pos = ui.seek_target_ms;
            ui.seek_target_ms = -1;
            start_playback(s, &ui.now_playing, ui.playing_index, pos);
            break;
        }

        /* Natural end: auto-advance to the next episode in the list */
        if (vs.state == VIDEO_STOPPED && !ui.user_stopped && ui.transcode_session[0]) {
            px_report_timeline(s, &ui.now_playing, PX_STATE_STOPPED, ui.now_playing.duration_ms, ui.transcode_session);
            px_stop_transcode(s, ui.transcode_session);
            ui.transcode_session[0] = '\0';
            int next = ui.playing_index + 1;
            bool advanced = false;
            if (g_config.auto_advance && ui.now_playing.type == PX_ITEM_EPISODE &&
                next < ui.list.count && ui.list.items[next].type == PX_ITEM_EPISODE)
                advanced = start_playback(s, &ui.list.items[next], next, 0);
            if (!advanced) ui.view = ui.return_view;
        }
        break;
    }

    case VIEW_SETTINGS: {
        if (kdown & KEY_DUP)   ui.set_sel = (ui.set_sel + SET_COUNT - 1) % SET_COUNT;
        if (kdown & KEY_DDOWN) ui.set_sel = (ui.set_sel + 1) % SET_COUNT;
        if (kdown & KEY_A) {
            switch (ui.set_sel) {
            case SET_QUALITY:
                /* Software decoding (Old 3DS) tops out at 240p */
                g_config.quality = (g_config.quality + 1) %
                                   (video_player_uses_software() ? 2 : QUALITY_COUNT);
                g_config.video_kbps = quality_get(g_config.quality)->default_kbps;
                break;
            case SET_VIDEO: g_config.video_kbps = cycle(k_video_rates, 8, g_config.video_kbps); break;
            case SET_AUDIO: g_config.audio_kbps = cycle(k_audio_rates, 3, g_config.audio_kbps); break;
            case SET_SUBS: g_config.burn_subtitles = !g_config.burn_subtitles; break;
            case SET_AUTONEXT: g_config.auto_advance = !g_config.auto_advance; break;
            case SET_OLD3DS:
                g_config.old3ds_mode = !g_config.old3ds_mode;
                apply_old3ds_mode(g_config.old3ds_mode);
                if (g_config.old3ds_mode) {
                    /* Start the test where a real Old 3DS would be: 144p */
                    g_config.quality = 0;
                    g_config.video_kbps = quality_get(0)->default_kbps;
                }
                break;
            case SET_SERVER: config_save(&g_config); load_servers(s); return;
            case SET_SIGNOUT: sign_out(s); return;
            }
            config_save(&g_config);
        }
        if (kdown & KEY_B) {
            config_save(&g_config);
            ui.view = ui.return_view;
        }
        break;
    }
    }
}

/* ── Render ────────────────────────────────────────────────────────── */

static void render_top_brand(const char *line)
{
    text_center(80, 1.1f, COLOR_ACCENT, TOP_W, "Plex 3DS");
    if (line) text_center(130, 0.5f, COLOR_TEXT_DIM, TOP_W, line);
    text(8, TOP_H - 18, 0.4f, COLOR_TEXT_DIM, 0, "v" APP_VERSION);
}

static void render_top_details(const px_session_t *s)
{
    if (ui.list.count == 0) { render_top_brand(s->server_name); return; }
    const px_item_t *it = &ui.list.items[ui.sel];

    /* Posters load in the background: the selected item first, then the
     * ones a scroll is likely to land on next. Scrolling never waits. */
    poster_wants_begin();
    static const int order[] = { 0, 1, -1, 2, 3, -2 };
    for (int k = 0; k < 6; k++) {
        int i = ui.sel + order[k];
        if (i >= 0 && i < ui.list.count) poster_want(s, ui.list.items[i].thumb);
    }
    poster_wants_end();

    float tx = 20;
    if (it->thumb[0]) {
        if (!poster_draw(it->thumb, 16, 30, 150))
            rect(16 + 25, 30, 100, 150, COLOR_CARD);   /* placeholder */
        tx = 180;
    }
    float w = TOP_W - tx - 12;
    text(tx, 40, 0.7f, COLOR_TEXT, w, it->title);
    char line[160];
    item_line2(it, line, sizeof(line));
    text(tx, 70, 0.5f, COLOR_TEXT_DIM, w, line);
    if (it->view_offset_ms > 0 && it->duration_ms > 0) {
        char at[16], rest[48];
        fmt_ms(it->view_offset_ms, at, sizeof(at));
        snprintf(rest, sizeof(rest), "Resume from %s", at);
        text(tx, 95, 0.45f, COLOR_ACCENT, w, rest);
        rect(tx, 115, w, 4, COLOR_CARD);
        rect(tx, 115, w * (float)it->view_offset_ms / (float)it->duration_ms, 4, COLOR_ACCENT);
    }
    if (px_item_is_playable(it)) {
        text(tx, 190, 0.45f, COLOR_TEXT_DIM, w,
             it->view_offset_ms > 0 ? "A: Resume   Y: Start over" : "A: Play");
    }
    text(8, TOP_H - 18, 0.4f, COLOR_TEXT_DIM, 300, s->server_name);
}

static void render_signin(void)
{
    C2D_TargetClear(s_top, rgba(COLOR_BG));
    C2D_SceneBegin(s_top);
    text_center(24, 0.6f, COLOR_TEXT, TOP_W, "Sign in to Plex");
    text_center(60, 0.5f, COLOR_TEXT_DIM, TOP_W, "On your phone or computer, go to");
    text_center(82, 0.75f, COLOR_ACCENT, TOP_W, "plex.tv/link");
    text_center(118, 0.5f, COLOR_TEXT_DIM, TOP_W, "and enter this code:");
    if (ui.pin_code[0]) {
        rect(110, 145, 180, 56, COLOR_CARD);
        text_center(150, 1.4f, COLOR_TEXT, TOP_W, ui.pin_code);
    }

    C2D_TargetClear(s_bottom, rgba(COLOR_BG));
    C2D_SceneBegin(s_bottom);
    header("Sign in", NULL);
    if (ui.pin_code[0]) {
        text_center(70, 0.5f, COLOR_TEXT, BOT_W, "Waiting for you to enter the code...");
        int left = 900 - (int)((osGetTime() - ui.pin_created_ms) / 1000);
        if (left < 0) left = 0;
        char t[64];
        snprintf(t, sizeof(t), "Code expires in %d:%02d", left / 60, left % 60);
        text_center(95, 0.45f, COLOR_TEXT_DIM, BOT_W, t);
    }
    if (ui.status[0]) scroll_text(10, 140, 0.45f, COLOR_ERROR, BOT_W - 20, ui.status);
    footer(ui.pin_code[0] ? "X: New code   START: Exit" : "A: Try again   START: Exit");
}

static void render_servers(const px_session_t *s)
{
    C2D_TargetClear(s_top, rgba(COLOR_BG));
    C2D_SceneBegin(s_top);
    char who[160];
    snprintf(who, sizeof(who), "Signed in as %s", s->username[0] ? s->username : "Plex user");
    render_top_brand(who);

    C2D_TargetClear(s_bottom, rgba(COLOR_BG));
    C2D_SceneBegin(s_bottom);
    header("Choose a server", NULL);
    for (int r = 0; r < VISIBLE_ROWS; r++) {
        int i = ui.server_scroll + r;
        if (i >= ui.servers.count) break;
        const px_server_t *srv = &ui.servers.servers[i];
        float y = LIST_TOP + r * ROW_H;
        if (i == ui.server_sel) rect(0, y, BOT_W, ROW_H, COLOR_HIGHLIGHT);
        text(10, y + 3, 0.5f, COLOR_TEXT, BOT_W - 30, srv->name);
        bool has_relay = false;
        for (int c = 0; c < srv->n_conns; c++) if (srv->conns[c].relay) has_relay = true;
        char l2[96];
        snprintf(l2, sizeof(l2), "%s%s  %s", srv->owned ? "Yours" : "Shared with you",
                 srv->presence ? "" : "  (offline?)",
                 srv->same_network ? "On this network" :
                 (srv->n_conns > (has_relay ? 1 : 0) ? "Remote" : "Remote, relay only"));
        text(10, y + 18, 0.4f, srv->presence ? COLOR_TEXT_DIM : COLOR_ERROR, BOT_W - 30, l2);
        if (srv->client_id[0] && strcmp(srv->client_id, s->server_id) == 0)
            rect(BOT_W - 16, y + 14, 6, 6, COLOR_OK);
    }
    if (ui.status[0]) scroll_text(10, BOT_H - FOOTER_H - 20, 0.42f, COLOR_ERROR, BOT_W - 20, ui.status);
    footer("A: Connect  Y: Refresh  SELECT: Sign out");
}

static void render_list(const px_session_t *s)
{
    C2D_TargetClear(s_top, rgba(COLOR_BG));
    C2D_SceneBegin(s_top);
    render_top_details(s);

    C2D_TargetClear(s_bottom, rgba(COLOR_BG));
    C2D_SceneBegin(s_bottom);

    char title[160], right[32] = "";
    if (ui.view == VIEW_HOME) snprintf(title, sizeof(title), "%s", s->server_name);
    else if (ui.in_search) snprintf(title, sizeof(title), "Search results");
    else snprintf(title, sizeof(title), "%s", ui.stack[ui.depth - 1].title);
    if (ui.list.total_count > PX_MAX_ITEMS) {
        int page = ui.list.start_index / PX_MAX_ITEMS + 1;
        int pages = (ui.list.total_count + PX_MAX_ITEMS - 1) / PX_MAX_ITEMS;
        snprintf(right, sizeof(right), "Page %d/%d", page, pages);
    } else if (ui.list.count > 0) {
        snprintf(right, sizeof(right), "%d/%d", ui.sel + 1, ui.list.count);
    }
    header(title, right);
    draw_item_list(&ui.list, ui.sel, ui.scroll);
    if (ui.status[0]) {
        rect(0, BOT_H - FOOTER_H - 20, BOT_W, 20, COLOR_CARD);
        scroll_text(6, BOT_H - FOOTER_H - 17, 0.42f, COLOR_ERROR, BOT_W - 12, ui.status);
    }
    if (ui.view == VIEW_HOME)
        footer("A: Open  SELECT: Search  X: Settings");
    else if (ui.list.total_count > PX_MAX_ITEMS)
        footer("A: Open  B: Back  L/R: Page  SELECT: Search");
    else
        footer("A: Open  B: Back  SELECT: Search  X: Settings");
}

static void render_player(void)
{
    video_status_t vs = video_player_get_status();

    C2D_TargetClear(s_top, rgba(0x000000FF));
    C2D_SceneBegin(s_top);
    if (vs.state == VIDEO_ERROR) {
        text_center(70, 0.7f, COLOR_ERROR, TOP_W, "Playback error");
        text(20, 110, 0.45f, COLOR_TEXT, TOP_W - 40,
             vs.error_msg[0] ? vs.error_msg : "The stream could not be played");
        text_center(180, 0.45f, COLOR_TEXT_DIM, TOP_W, "Press any button to go back");
    } else if (vs.state == VIDEO_LOADING) {
        text_center(95, 0.7f, COLOR_ACCENT, TOP_W, "Buffering...");
        text_center(130, 0.45f, COLOR_TEXT_DIM, TOP_W, ui.now_playing.title);
    } else {
        video_player_render_frame();
    }

    C2D_TargetClear(s_bottom, rgba(0x000000FF));
    C2D_SceneBegin(s_bottom);
    if (ui.bottom_hidden) return;

    text(12, 10, 0.55f, COLOR_TEXT, BOT_W - 24, ui.now_playing.title);
    if (ui.now_playing.subtitle[0]) {
        char l2[160];
        snprintf(l2, sizeof(l2), "%s  S%dE%d", ui.now_playing.subtitle,
                 ui.now_playing.parent_index, ui.now_playing.index);
        text(12, 30, 0.42f, COLOR_TEXT_DIM, BOT_W - 24, l2);
    }

    int64_t pos = ui.seek_target_ms >= 0 ? ui.seek_target_ms : vs.position_ticks / 10000;
    int64_t dur = ui.now_playing.duration_ms;
    float p = (dur > 0) ? (float)pos / (float)dur : 0.0f;
    if (p > 1.0f) p = 1.0f;
    rect(20, 70, 280, 6, COLOR_CARD);
    rect(20, 70, 280 * p, 6, COLOR_ACCENT);
    char a[16], b[16];
    fmt_ms(pos, a, sizeof(a));
    fmt_ms(dur, b, sizeof(b));
    text(20, 80, 0.42f, COLOR_TEXT_DIM, 0, a);
    text(250, 80, 0.42f, COLOR_TEXT_DIM, 0, b);

    const char *st = "Stopped";
    switch (vs.state) {
    case VIDEO_LOADING: st = "Buffering..."; break;
    case VIDEO_PLAYING: st = "Playing"; break;
    case VIDEO_PAUSED:  st = "Paused"; break;
    case VIDEO_ERROR:   st = "Error"; break;
    default: break;
    }
    if (ui.seek_target_ms >= 0) st = "Seeking...";
    text_center(105, 0.6f, COLOR_ACCENT, BOT_W, st);

    char diag[96];
    snprintf(diag, sizeof(diag), "%dx%d  dec %.0f fps  disp %.0f fps  buf %d%%",
             vs.video_width, vs.video_height, vs.decode_fps, vs.display_fps, vs.buffer_percent);
    text_center(135, 0.38f, COLOR_TEXT_DIM, BOT_W, diag);

    text(12, 180, 0.42f, COLOR_TEXT, BOT_W - 24, "A: Pause   L/R: -/+30s   ZL/ZR: -/+5min");
    text(12, 198, 0.42f, COLOR_TEXT, BOT_W - 24, "B: Stop   D-pad Down: screen off");
}

static void render_settings(const px_session_t *s)
{
    C2D_TargetClear(s_top, rgba(COLOR_BG));
    C2D_SceneBegin(s_top);
    char who[256];
    snprintf(who, sizeof(who), "%s on %s", s->username, s->server_name);
    render_top_brand(who);

    C2D_TargetClear(s_bottom, rgba(COLOR_BG));
    C2D_SceneBegin(s_bottom);
    header("Settings", NULL);
    const char *labels[SET_COUNT] = {
        "Quality", "Video bitrate", "Audio bitrate", "Subtitles", "Play next episode",
        "Old 3DS mode", "Change server", "Sign out"
    };
    for (int i = 0; i < SET_COUNT; i++) {
        float y = LIST_TOP + 2 + i * 24;
        if (i == ui.set_sel) rect(0, y, BOT_W, 24, COLOR_HIGHLIGHT);
        text(12, y + 5, 0.5f, i == SET_SIGNOUT ? COLOR_ERROR : COLOR_TEXT, 170, labels[i]);
        char v[PX_MAX_NAME] = "";
        switch (i) {
        case SET_QUALITY: {
            int qi = g_config.quality;
            if (video_player_uses_software() && qi > 1) qi = 1;  /* what will play */
            snprintf(v, sizeof(v), "%s", quality_get(qi)->name);
            break;
        }
        case SET_VIDEO: snprintf(v, sizeof(v), "%d kbps", g_config.video_kbps); break;
        case SET_AUDIO: snprintf(v, sizeof(v), "%d kbps", g_config.audio_kbps); break;
        case SET_SUBS: snprintf(v, sizeof(v), "%s", g_config.burn_subtitles ? "Burn in" : "Off"); break;
        case SET_AUTONEXT: snprintf(v, sizeof(v), "%s", g_config.auto_advance ? "On" : "Off"); break;
        case SET_OLD3DS: snprintf(v, sizeof(v), "%s", g_config.old3ds_mode ? "On (test)" : "Off"); break;
        case SET_SERVER: snprintf(v, sizeof(v), "%s", s->server_name); break;
        default: break;
        }
        text(190, y + 6, 0.45f, COLOR_ACCENT, 125, v);
    }
    footer("A: Change   B: Back   START: Exit");
}

void ui_render(const px_session_t *session)
{
    C2D_TextBufClear(s_text);
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    switch (ui.view) {
    case VIEW_SIGNIN:   render_signin(); break;
    case VIEW_SERVERS:  render_servers(session); break;
    case VIEW_HOME:
    case VIEW_BROWSE:   render_list(session); break;
    case VIEW_PLAYER:   render_player(); break;
    case VIEW_SETTINGS: render_settings(session); break;
    }
    C3D_FrameEnd(0);
}
