/**
 * config.h - Persistent settings at sdmc:/3ds/plex-3ds/config.ini
 *
 * Holds the plex.tv token, the chosen server and playback preferences.
 * The token is stored in plain text on the SD card, like the reference
 * Jellyfin client does. Anyone with the SD card can read it.
 */

#ifndef PLEX3DS_CONFIG_H
#define PLEX3DS_CONFIG_H

#include <stdbool.h>
#include "api/plex.h"

#define CONFIG_DIR  "sdmc:/3ds/plex-3ds"
#define CONFIG_PATH "sdmc:/3ds/plex-3ds/config.ini"

typedef struct {
    char client_id[PX_MAX_ID];
    char user_token[PX_MAX_TOKEN];
    char username[PX_MAX_NAME];
    char server_name[PX_MAX_NAME];
    char server_id[PX_MAX_ID];
    char server_url[PX_MAX_URL];
    char server_token[PX_MAX_TOKEN];
    bool server_local;
    int  quality;         /* index into quality_get(), default 1 = 240p */
    int  video_kbps;      /* default 500 */
    int  audio_kbps;      /* default 128 */
    bool burn_subtitles;  /* default false */
    bool auto_advance;    /* next episode, default true */
    bool old3ds_mode;     /* New 3DS acts like an Old 3DS: 268 MHz, no L2, software video */
} app_config_t;

/* Video quality presets: the size Plex transcodes to. Frames bigger than
 * the 400x240 top screen are shrunk to fit on the 3DS. */
typedef struct {
    const char *name;
    int width, height;
    int default_kbps;     /* video bitrate picked when switching to it */
} quality_t;

#define QUALITY_COUNT 4
#define QUALITY_DEFAULT 1
const quality_t *quality_get(int index);

/** Load settings; missing file or keys get defaults. */
bool config_load(app_config_t *c);
bool config_save(const app_config_t *c);
/** Generate a random client id once and keep it. */
void config_ensure_client_id(app_config_t *c);

/** Copy between saved config and the live session. */
void config_to_session(const app_config_t *c, px_session_t *s);
void config_from_session(app_config_t *c, const px_session_t *s);

#endif
