/**
 * plex.h - Plex API client (plex.tv account + Plex Media Server)
 *
 * Covers the three things the 3DS needs:
 *   1. Sign-in with a plex.tv PIN ("link code" entered at plex.tv/link)
 *   2. Discovering the account's servers and picking a reachable connection
 *   3. Browsing libraries and building a universal-transcoder stream URL
 *      that returns H.264 Baseline + AAC in MPEG-TS at 400x240.
 *
 * Uses libcurl + cJSON. All calls are synchronous (blocking), made from
 * the main thread, except the video stream itself which video_player.c
 * fetches on its own network thread.
 */

#ifndef PLEX_API_H
#define PLEX_API_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PX_MAX_URL      512
#define PX_URL_BUF      3072   /* transcode URLs with a client profile are long */
#define PX_MAX_TOKEN    128
#define PX_MAX_NAME     128
#define PX_MAX_ID       64
#define PX_MAX_PATH     256
#define PX_MAX_ITEMS    50     /* items per page */
#define PX_MAX_SERVERS  16
#define PX_MAX_CONNS    8

#define PLEX_PRODUCT    "Plex 3DS"
#define PLEX_PLATFORM   "Nintendo 3DS"
#define PLEX_DEVICE     "Nintendo 3DS"

/* ── Types ─────────────────────────────────────────────────────────── */

typedef enum {
    PX_ITEM_SECTION,   /* a library (Movies, TV Shows, ...) */
    PX_ITEM_MOVIE,
    PX_ITEM_SHOW,
    PX_ITEM_SEASON,
    PX_ITEM_EPISODE,
    PX_ITEM_CLIP,      /* "Other Videos" / home video libraries */
    PX_ITEM_UNKNOWN
} px_item_type_t;

typedef struct {
    char key[PX_MAX_ID];            /* ratingKey (metadata) or section key */
    char title[PX_MAX_NAME];
    char subtitle[PX_MAX_NAME];     /* show name for episodes/seasons */
    char thumb[PX_MAX_PATH];        /* server-relative image path */
    px_item_type_t type;
    int  year;
    int  index;                     /* episode / season number */
    int  parent_index;              /* season number for episodes */
    int64_t duration_ms;
    int64_t view_offset_ms;         /* resume point */
    bool watched;
} px_item_t;

typedef struct {
    px_item_t items[PX_MAX_ITEMS];
    int count;
    int total_count;
    int start_index;
} px_item_list_t;

typedef struct {
    char uri[PX_MAX_URL];           /* ready-to-use base URL, no trailing slash */
    bool local;
    bool relay;
} px_connection_t;

typedef struct {
    char name[PX_MAX_NAME];
    char client_id[PX_MAX_ID];      /* server machine identifier */
    char access_token[PX_MAX_TOKEN];/* token to use against this server */
    bool owned;
    bool presence;                  /* plex.tv thinks it is online */
    bool same_network;              /* on our LAN (plex.tv publicAddressMatches, or it answered on its LAN address) */
    bool lan_probed;                /* LAN address already tried while listing, and it didn't answer */
    px_connection_t conns[PX_MAX_CONNS];
    int n_conns;
} px_server_t;

typedef struct {
    px_server_t servers[PX_MAX_SERVERS];
    int count;
} px_server_list_t;

typedef struct {
    /* Identity of this 3DS (X-Plex-Client-Identifier) */
    char client_id[PX_MAX_ID];

    /* plex.tv account */
    char user_token[PX_MAX_TOKEN];
    char username[PX_MAX_NAME];
    bool signed_in;

    /* Selected server */
    char server_name[PX_MAX_NAME];
    char server_id[PX_MAX_ID];
    char server_url[PX_MAX_URL];
    char server_token[PX_MAX_TOKEN];
    bool server_local;              /* connected over the LAN (location=lan) */
    bool has_server;
} px_session_t;

typedef enum {
    PX_PIN_WAITING = 0,
    PX_PIN_LINKED  = 1,
    PX_PIN_EXPIRED = -1,
    PX_PIN_ERROR   = -2,
} px_pin_status_t;

typedef enum {
    PX_STATE_PLAYING,
    PX_STATE_PAUSED,
    PX_STATE_STOPPED,
} px_play_state_t;

/* ── Lifecycle ─────────────────────────────────────────────────────── */

bool px_init(void);
void px_cleanup(void);

/** Last error, human readable, for showing on screen. */
const char *px_last_error(void);

/* ── plex.tv sign-in (PIN / link code) ─────────────────────────────── */

/**
 * Request a new 4-character link code. The user enters it at
 * https://plex.tv/link. Returns the PIN id to poll with.
 */
bool px_pin_create(const px_session_t *s, char *code_out, int code_len,
                   int64_t *pin_id_out);

/**
 * Check whether the user has entered the code. On PX_PIN_LINKED the
 * session's user_token, username and signed_in are filled in.
 * Poll no faster than once every 2 seconds.
 */
px_pin_status_t px_pin_poll(px_session_t *s, int64_t pin_id);

/** Check that a saved user token still works (and refresh username). */
bool px_validate_user(px_session_t *s);

/** Forget the account and server. Does not touch saved config. */
void px_sign_out(px_session_t *s);

/* ── Servers ───────────────────────────────────────────────────────── */

/** List Plex Media Servers this account can reach. */
bool px_get_servers(const px_session_t *s, px_server_list_t *out);

/**
 * Try the server's connections in order (local direct, remote direct,
 * relay) and select the first that answers. Fills the server_* fields.
 */
bool px_select_server(px_session_t *s, const px_server_t *server);

/** Re-check a saved server_url/token; true if the server answers. */
bool px_ping_server(const px_session_t *s);

/* ── Library ───────────────────────────────────────────────────────── */

/** Video libraries (movie / show sections) on the selected server. */
bool px_get_sections(const px_session_t *s, px_item_list_t *out);

/** Children of a section, show or season, paginated. */
bool px_get_children(const px_session_t *s, const px_item_t *parent,
                     int start, int limit, px_item_list_t *out);

/** "On Deck" / continue watching. */
bool px_get_on_deck(const px_session_t *s, px_item_list_t *out);

/** Search movies, shows and episodes. */
bool px_search(const px_session_t *s, const char *query, px_item_list_t *out);

static inline bool px_item_is_playable(const px_item_t *it)
{
    return it->type == PX_ITEM_MOVIE || it->type == PX_ITEM_EPISODE ||
           it->type == PX_ITEM_CLIP;
}

static inline bool px_item_is_container(const px_item_t *it)
{
    return it->type == PX_ITEM_SECTION || it->type == PX_ITEM_SHOW ||
           it->type == PX_ITEM_SEASON;
}

/* ── Playback ──────────────────────────────────────────────────────── */

typedef struct {
    int max_width;          /* 400 for the top screen */
    int max_height;         /* 240 (144 / 360 / 480 with the quality setting) */
    int video_kbps;         /* e.g. 500 */
    int audio_kbps;         /* e.g. 128 */
    bool burn_subtitles;
} px_stream_opts_t;

/**
 * Ask the server for a transcode decision, then build the URL of the
 * transcoded HLS stream (MPEG-TS segments, H.264 L3.1, AAC stereo).
 * session_out receives the transcode session id, which must be passed
 * to px_stop_transcode() when playback stops. If session_out is not
 * empty on entry (a seek), that session id is reused so the server
 * replaces the old transcode instead of starting a second one.
 */
bool px_build_stream_url(const px_session_t *s, const px_item_t *item,
                         int64_t offset_ms, const px_stream_opts_t *opts,
                         char *url_out, int url_len,
                         char *session_out, int session_len);

/** Tell the server to kill a transcode session (best effort). */
void px_stop_transcode(const px_session_t *s, const char *transcode_session);

/** Report position to the server so resume points and "Now Playing" work. */
void px_report_timeline(const px_session_t *s, const px_item_t *item,
                        px_play_state_t state, int64_t time_ms,
                        const char *transcode_session);

/** URL of a resized poster image (JPEG) for a server-relative thumb path. */
void px_image_url(const px_session_t *s, const char *thumb, int w, int h,
                  char *url_out, int url_len);

#ifdef __cplusplus
}
#endif

/** Attach the shared TLS-session/DNS cache to a curl handle (any thread). */
void px_curl_use_share(void *curl);
/** Server we expect to use; its LAN address gets a second, longer probe. */
void px_set_preferred_server(const char *machine_id);

/** Only probe the preferred server's LAN address in px_get_servers(). */
void px_set_probe_only_preferred(bool on);
/** Playback id sent as X-Plex-Session-Identifier; kept across seeks. */
void px_set_playback_session(const char *id);

#endif /* PLEX_API_H */
