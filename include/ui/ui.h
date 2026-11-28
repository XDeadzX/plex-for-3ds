/**
 * ui.h - Dual-screen UI
 *
 * Top screen (400x240): branding, link code, poster + details, video.
 * Bottom screen (320x240): lists and playback controls (touch + buttons).
 */

#ifndef PLEX3DS_UI_H
#define PLEX3DS_UI_H

#include <stdbool.h>
#include <3ds.h>
#include "api/plex.h"

#define TOP_W    400
#define TOP_H    240
#define BOT_W    320
#define BOT_H    240

/* Plex-ish palette (0xRRGGBBAA) */
#define COLOR_BG          0x1F1F1FFF
#define COLOR_CARD        0x2C2C2CFF
#define COLOR_ACCENT      0xE5A00DFF   /* Plex amber */
#define COLOR_TEXT        0xEEEEEEFF
#define COLOR_TEXT_DIM    0x9A9A9AFF
#define COLOR_HIGHLIGHT   0xE5A00D40
#define COLOR_ERROR       0xE86A6AFF
#define COLOR_OK          0x8FD18FFF

typedef enum {
    VIEW_SIGNIN,     /* plex.tv/link code */
    VIEW_SERVERS,    /* pick a Plex Media Server */
    VIEW_HOME,       /* Continue Watching + libraries */
    VIEW_BROWSE,     /* items inside a library / show / season */
    VIEW_PLAYER,     /* video playback */
    VIEW_SETTINGS,
} ui_view_t;

bool ui_init(void);
void ui_cleanup(void);

/** Decide the first view from the restored session (may hit the network). */
void ui_start(px_session_t *session);

void ui_update(px_session_t *session, u32 kdown, u32 kheld, touchPosition touch);
void ui_render(const px_session_t *session);

/** Stop playback and tell the server (call before exit). */
void ui_shutdown_playback(const px_session_t *session);

/** Defined in main.c: switch the Old 3DS test mode on or off. */
void apply_old3ds_mode(bool on);

#endif
