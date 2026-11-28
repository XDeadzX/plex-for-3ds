/**
 * config.c - Simple key=value settings file on the SD card
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <3ds.h>

#include "util/config.h"

static const quality_t k_qualities[QUALITY_COUNT] = {
    { "144p",              256, 144,  300 },
    { "240p",              400, 240,  600 },
    { "360p",              640, 360, 1000 },
    { "480p (experimental)", 854, 480, 1200 },
};

const quality_t *quality_get(int index)
{
    if (index < 0 || index >= QUALITY_COUNT) index = QUALITY_DEFAULT;
    return &k_qualities[index];
}

static void set_defaults(app_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->quality = QUALITY_DEFAULT;
    c->video_kbps = 500;
    c->audio_kbps = 128;
    c->burn_subtitles = false;
    c->auto_advance = true;
}

#define STR_KEY(name) \
    if (strcmp(key, #name) == 0) { snprintf(c->name, sizeof(c->name), "%s", val); continue; }
#define INT_KEY(name) \
    if (strcmp(key, #name) == 0) { c->name = atoi(val); continue; }

bool config_load(app_config_t *c)
{
    set_defaults(c);
    FILE *f = fopen(CONFIG_PATH, "r");
    if (!f) return false;

    char line[768];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '#' || line[0] == '[' || line[0] == '\0') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line, *val = eq + 1;

        STR_KEY(client_id)
        STR_KEY(user_token)
        STR_KEY(username)
        STR_KEY(server_name)
        STR_KEY(server_id)
        STR_KEY(server_url)
        STR_KEY(server_token)
        INT_KEY(quality)
        INT_KEY(video_kbps)
        INT_KEY(audio_kbps)
        if (strcmp(key, "server_local") == 0)   { c->server_local = atoi(val) != 0; continue; }
        if (strcmp(key, "burn_subtitles") == 0) { c->burn_subtitles = atoi(val) != 0; continue; }
        if (strcmp(key, "auto_advance") == 0)   { c->auto_advance = atoi(val) != 0; continue; }
        if (strcmp(key, "old3ds_mode") == 0)    { c->old3ds_mode = atoi(val) != 0; continue; }
    }
    fclose(f);

    if (c->quality < 0 || c->quality >= QUALITY_COUNT) c->quality = QUALITY_DEFAULT;
    if (c->video_kbps < 100 || c->video_kbps > 4000) c->video_kbps = 500;
    if (c->audio_kbps < 32  || c->audio_kbps > 320)  c->audio_kbps = 128;
    return true;
}

bool config_save(const app_config_t *c)
{
    mkdir("sdmc:/3ds", 0755);
    mkdir(CONFIG_DIR, 0755);
    FILE *f = fopen(CONFIG_PATH, "w");
    if (!f) return false;
    fprintf(f, "[plex-3ds]\n");
    fprintf(f, "client_id=%s\n", c->client_id);
    fprintf(f, "user_token=%s\n", c->user_token);
    fprintf(f, "username=%s\n", c->username);
    fprintf(f, "server_name=%s\n", c->server_name);
    fprintf(f, "server_id=%s\n", c->server_id);
    fprintf(f, "server_url=%s\n", c->server_url);
    fprintf(f, "server_token=%s\n", c->server_token);
    fprintf(f, "server_local=%d\n", c->server_local ? 1 : 0);
    fprintf(f, "quality=%d\n", c->quality);
    fprintf(f, "video_kbps=%d\n", c->video_kbps);
    fprintf(f, "audio_kbps=%d\n", c->audio_kbps);
    fprintf(f, "burn_subtitles=%d\n", c->burn_subtitles ? 1 : 0);
    fprintf(f, "auto_advance=%d\n", c->auto_advance ? 1 : 0);
    fprintf(f, "old3ds_mode=%d\n", c->old3ds_mode ? 1 : 0);
    fclose(f);
    return true;
}

void config_ensure_client_id(app_config_t *c)
{
    if (c->client_id[0]) return;
    /* Random 128-bit id from the system tick and the PS service RNG */
    u8 rnd[16] = {0};
    if (R_SUCCEEDED(psInit())) {
        PS_GenerateRandomBytes(rnd, sizeof(rnd));
        psExit();
    }
    u64 t = svcGetSystemTick();
    for (int i = 0; i < 8; i++) rnd[i] ^= (u8)(t >> (i * 8));
    snprintf(c->client_id, sizeof(c->client_id),
             "plex3ds-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7],
             rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);
    config_save(c);
}

void config_to_session(const app_config_t *c, px_session_t *s)
{
    memset(s, 0, sizeof(*s));
    snprintf(s->client_id, sizeof(s->client_id), "%s", c->client_id);
    snprintf(s->user_token, sizeof(s->user_token), "%s", c->user_token);
    snprintf(s->username, sizeof(s->username), "%s", c->username);
    snprintf(s->server_name, sizeof(s->server_name), "%s", c->server_name);
    snprintf(s->server_id, sizeof(s->server_id), "%s", c->server_id);
    snprintf(s->server_url, sizeof(s->server_url), "%s", c->server_url);
    snprintf(s->server_token, sizeof(s->server_token), "%s", c->server_token);
    s->signed_in = c->user_token[0] != '\0';
    s->has_server = c->server_url[0] != '\0';
    s->server_local = c->server_local;
}

void config_from_session(app_config_t *c, const px_session_t *s)
{
    snprintf(c->user_token, sizeof(c->user_token), "%s", s->user_token);
    snprintf(c->username, sizeof(c->username), "%s", s->username);
    snprintf(c->server_name, sizeof(c->server_name), "%s", s->server_name);
    snprintf(c->server_id, sizeof(c->server_id), "%s", s->server_id);
    snprintf(c->server_url, sizeof(c->server_url), "%s", s->server_url);
    snprintf(c->server_token, sizeof(c->server_token), "%s", s->server_token);
    c->server_local = s->server_local;
}
