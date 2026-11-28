/**
 * plex.c - Plex API client implementation
 *
 * plex.tv endpoints (account):
 *   POST /api/v2/pins              create a link code
 *   GET  /api/v2/pins/{id}         poll; authToken is set once linked
 *   GET  /api/v2/user              validate token, read username
 *   GET  /api/v2/resources         servers + their connections
 *
 * Plex Media Server endpoints (library + playback):
 *   GET /identity                              reachability check
 *   GET /library/sections                      libraries
 *   GET /library/sections/{key}/all            items in a library
 *   GET /library/metadata/{key}/children       seasons / episodes
 *   GET /library/onDeck                        continue watching
 *   GET /hubs/search?query=                    search
 *   GET /video/:/transcode/universal/decision  transcode decision
 *   GET /video/:/transcode/universal/start     the transcoded stream
 *   GET /video/:/transcode/universal/stop      kill a transcode
 *   GET /:/timeline                            playback progress
 *   GET /photo/:/transcode                     resized posters
 */

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <3ds.h>
#include <curl/curl.h>

#include "api/plex.h"
#include "api/cJSON.h"
#include "util/log.h"

#define PLEX_TV "https://plex.tv"

static CURL *s_curl = NULL;
static char s_preferred_id[PX_MAX_ID];
static bool s_probe_only_preferred;
static char s_play_id[48];

void px_set_probe_only_preferred(bool on) { s_probe_only_preferred = on; }

/* One id per watch of an item, kept across seeks. Each seek still gets a
 * new transcode session, but the dashboard groups by this id, so it shows
 * one player instead of one per seek (seen 2026-11-28: three entries). */
void px_set_playback_session(const char *id)
{
    snprintf(s_play_id, sizeof(s_play_id), "%s", id ? id : "");
}

void px_set_preferred_server(const char *machine_id)
{
    snprintf(s_preferred_id, sizeof(s_preferred_id), "%s", machine_id ? machine_id : "");
}

/* ── Shared TLS sessions ───────────────────────────────────────────
 * Every HTTPS connection to a remote server costs a full TLS handshake,
 * which takes the 3DS CPU a long time. Sharing the session cache (and
 * DNS) between all curl handles lets new connections resume a session
 * instead. Handles live on several threads, so the share needs locks. */
static CURLSH *s_share;
static LightLock s_share_locks[CURL_LOCK_DATA_LAST];

static void share_lock(CURL *h, curl_lock_data d, curl_lock_access a, void *u)
{
    (void)h; (void)a; (void)u;
    if (d < CURL_LOCK_DATA_LAST) LightLock_Lock(&s_share_locks[d]);
}

static void share_unlock(CURL *h, curl_lock_data d, void *u)
{
    (void)h; (void)u;
    if (d < CURL_LOCK_DATA_LAST) LightLock_Unlock(&s_share_locks[d]);
}

void px_curl_use_share(void *curl)
{
    if (s_share && curl) curl_easy_setopt((CURL *)curl, CURLOPT_SHARE, s_share);
}
static char  s_error[160];

/* ── Small helpers ─────────────────────────────────────────────────── */

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_error, sizeof(s_error), fmt, ap);
    va_end(ap);
    log_write("PLEX: %s", s_error);
}

const char *px_last_error(void)
{
    return s_error;
}

typedef struct {
    char  *data;
    size_t size;
    size_t cap;
} buf_t;

static size_t buf_write(void *ptr, size_t size, size_t nmemb, void *ud)
{
    buf_t *b = (buf_t *)ud;
    size_t n = size * nmemb;
    if (b->size + n + 1 > b->cap) {
        size_t cap = (b->cap + n + 1) * 2;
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

static char *url_escape(const char *s)
{
    return curl_easy_escape(s_curl, s ? s : "", 0);
}

/* Log a URL with every token value replaced, so debug.log can be shared. */
static void log_redacted_url(const char *method, const char *url, long code)
{
    char *copy = strdup(url);
    if (!copy) return;
    for (char *p = strstr(copy, "Token="); p; p = strstr(p, "Token=")) {
        p += 6;
        char *end = p + strcspn(p, "&");
        if (end - p > 3) {
            memmove(p + 3, end, strlen(end) + 1);
            memcpy(p, "***", 3);
        }
    }
    log_write("PLEX: %s %s -> %ld", method, copy, code);
    free(copy);
}

/**
 * One HTTP request with the X-Plex-* identification headers.
 * Returns parsed JSON (caller frees) or NULL. *code_out gets the status.
 */
/* When set, send only Accept, client id and token headers, so the
 * query string alone decides the client platform/profile. */
static bool s_min_headers = false;

static cJSON *http_json(const char *method, const char *url, const char *token,
                        const char *client_id, const char *form_body,
                        long timeout_s, long *code_out)
{
    if (code_out) *code_out = 0;
    if (!s_curl) return NULL;

    buf_t b = {0};
    char h_client[128], h_token[200];
    snprintf(h_client, sizeof(h_client), "X-Plex-Client-Identifier: %s",
             client_id ? client_id : "");

    struct curl_slist *hdr = NULL;
    hdr = curl_slist_append(hdr, "Accept: application/json");
    if (!s_min_headers) {
        hdr = curl_slist_append(hdr, "X-Plex-Product: " PLEX_PRODUCT);
        hdr = curl_slist_append(hdr, "X-Plex-Version: " APP_VERSION);
        hdr = curl_slist_append(hdr, "X-Plex-Platform: " PLEX_PLATFORM);
        hdr = curl_slist_append(hdr, "X-Plex-Device: " PLEX_DEVICE);
        hdr = curl_slist_append(hdr, "X-Plex-Device-Name: " PLEX_DEVICE);
    }
    hdr = curl_slist_append(hdr, h_client);
    if (token && token[0]) {
        snprintf(h_token, sizeof(h_token), "X-Plex-Token: %s", token);
        hdr = curl_slist_append(hdr, h_token);
    }

    curl_easy_reset(s_curl);
    px_curl_use_share(s_curl);
    curl_easy_setopt(s_curl, CURLOPT_URL, url);
    curl_easy_setopt(s_curl, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(s_curl, CURLOPT_WRITEFUNCTION, buf_write);
    curl_easy_setopt(s_curl, CURLOPT_WRITEDATA, &b);
    if (!s_min_headers)
        curl_easy_setopt(s_curl, CURLOPT_USERAGENT, "Plex-3DS/" APP_VERSION);
    curl_easy_setopt(s_curl, CURLOPT_TIMEOUT, timeout_s);
    curl_easy_setopt(s_curl, CURLOPT_CONNECTTIMEOUT, timeout_s < 8 ? timeout_s : 8L);
    curl_easy_setopt(s_curl, CURLOPT_FOLLOWLOCATION, 1L);
    /* The 3DS has no CA store. TODO: bundle a CA file for plex.tv. */
    curl_easy_setopt(s_curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(s_curl, CURLOPT_SSL_VERIFYHOST, 0L);
    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(s_curl, CURLOPT_POST, 1L);
        curl_easy_setopt(s_curl, CURLOPT_POSTFIELDS, form_body ? form_body : "");
    } else if (strcmp(method, "DELETE") == 0) {
        curl_easy_setopt(s_curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    }

    CURLcode res = curl_easy_perform(s_curl);
    curl_slist_free_all(hdr);

    long code = 0;
    curl_easy_getinfo(s_curl, CURLINFO_RESPONSE_CODE, &code);
    if (code_out) *code_out = code;

    if (res != CURLE_OK) {
        set_error("Network: %s", curl_easy_strerror(res));
        free(b.data);
        return NULL;
    }
    if (code < 200 || code >= 300) {
        set_error("HTTP %ld", code);
        log_redacted_url(method, url, code);
        if (b.data && b.size) {
            /* First part of the body: Plex sometimes says why */
            char snippet[200];
            snprintf(snippet, sizeof(snippet), "%s", b.data);
            for (char *p = snippet; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
            log_write("PLEX:   body: %s", snippet);
        }
        free(b.data);
        return NULL;
    }

    cJSON *json = (b.data && b.size) ? cJSON_Parse(b.data) : NULL;
    free(b.data);
    if (!json) {
        /* A 2xx with an empty body is still success for e.g. timeline */
        return cJSON_CreateObject();
    }
    return json;
}

static void jstr(const cJSON *o, const char *k, char *out, int n)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsString(v) && v->valuestring)
        snprintf(out, n, "%s", v->valuestring);
    else if (cJSON_IsNumber(v))
        snprintf(out, n, "%lld", (long long)v->valuedouble);
    else
        out[0] = '\0';
}

static int64_t jnum(const cJSON *o, const char *k, int64_t def)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(v)) return (int64_t)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring) return strtoll(v->valuestring, NULL, 10);
    return def;
}

static bool jbool(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsNumber(v)) return v->valueint != 0;
    if (cJSON_IsString(v) && v->valuestring)
        return strcmp(v->valuestring, "1") == 0 || strcmp(v->valuestring, "true") == 0;
    return false;
}

/* ── Lifecycle ─────────────────────────────────────────────────────── */

bool px_init(void)
{
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return false;
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) LightLock_Init(&s_share_locks[i]);
    s_share = curl_share_init();
    if (s_share) {
        curl_share_setopt(s_share, CURLSHOPT_LOCKFUNC, share_lock);
        curl_share_setopt(s_share, CURLSHOPT_UNLOCKFUNC, share_unlock);
        curl_share_setopt(s_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
        curl_share_setopt(s_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    }
    s_curl = curl_easy_init();
    return s_curl != NULL;
}

void px_cleanup(void)
{
    if (s_curl) curl_easy_cleanup(s_curl);
    s_curl = NULL;
    curl_global_cleanup();
}

/* ── plex.tv sign-in ───────────────────────────────────────────────── */

bool px_pin_create(const px_session_t *s, char *code_out, int code_len,
                   int64_t *pin_id_out)
{
    long code = 0;
    /* strong=false gives the short 4-character code plex.tv/link accepts */
    cJSON *j = http_json("POST", PLEX_TV "/api/v2/pins", NULL, s->client_id,
                         "strong=false", 15, &code);
    if (!j) return false;

    jstr(j, "code", code_out, code_len);
    *pin_id_out = jnum(j, "id", 0);
    cJSON_Delete(j);

    if (!code_out[0] || *pin_id_out == 0) {
        set_error("plex.tv returned no code");
        return false;
    }
    log_write("PLEX: pin %lld code %s", (long long)*pin_id_out, code_out);
    return true;
}

px_pin_status_t px_pin_poll(px_session_t *s, int64_t pin_id)
{
    char url[256];
    snprintf(url, sizeof(url), PLEX_TV "/api/v2/pins/%lld", (long long)pin_id);

    long code = 0;
    cJSON *j = http_json("GET", url, NULL, s->client_id, NULL, 10, &code);
    if (!j) return (code == 404) ? PX_PIN_EXPIRED : PX_PIN_ERROR;

    char token[PX_MAX_TOKEN];
    jstr(j, "authToken", token, sizeof(token));
    int64_t expires_in = jnum(j, "expiresIn", 1);
    cJSON_Delete(j);

    if (token[0]) {
        snprintf(s->user_token, sizeof(s->user_token), "%s", token);
        s->signed_in = true;
        px_validate_user(s); /* fills username; failure here is not fatal */
        return PX_PIN_LINKED;
    }
    return (expires_in <= 0) ? PX_PIN_EXPIRED : PX_PIN_WAITING;
}

bool px_validate_user(px_session_t *s)
{
    if (!s->user_token[0]) return false;
    long code = 0;
    cJSON *j = http_json("GET", PLEX_TV "/api/v2/user", s->user_token,
                         s->client_id, NULL, 10, &code);
    if (!j) {
        if (code == 401) s->signed_in = false;
        return false;
    }
    jstr(j, "username", s->username, sizeof(s->username));
    if (!s->username[0]) jstr(j, "title", s->username, sizeof(s->username));
    cJSON_Delete(j);
    s->signed_in = true;
    return true;
}

void px_sign_out(px_session_t *s)
{
    char id[PX_MAX_ID];
    snprintf(id, sizeof(id), "%s", s->client_id);
    memset(s, 0, sizeof(*s));
    snprintf(s->client_id, sizeof(s->client_id), "%s", id);
}

/* ── Servers ───────────────────────────────────────────────────────── */

static void add_conn(px_server_t *srv, const char *uri, bool local, bool relay)
{
    if (!uri[0] || srv->n_conns >= PX_MAX_CONNS) return;
    for (int i = 0; i < srv->n_conns; i++)
        if (strcmp(srv->conns[i].uri, uri) == 0) return;
    px_connection_t *c = &srv->conns[srv->n_conns++];
    snprintf(c->uri, sizeof(c->uri), "%s", uri);
    size_t n = strlen(c->uri);
    if (n && c->uri[n - 1] == '/') c->uri[n - 1] = '\0';
    c->local = local;
    c->relay = relay;
}

static bool server_answers_timeout(const char *base, const char *token,
                                   const char *client_id, char *machine_out, int n,
                                   long timeout_s);

bool px_get_servers(const px_session_t *s, px_server_list_t *out)
{
    memset(out, 0, sizeof(*out));
    long code = 0;
    cJSON *j = http_json("GET",
        PLEX_TV "/api/v2/resources?includeHttps=1&includeRelay=1&includeIPv6=0",
        s->user_token, s->client_id, NULL, 15, &code);
    if (!j) return false;
    if (!cJSON_IsArray(j)) { cJSON_Delete(j); return false; }

    const cJSON *res;
    cJSON_ArrayForEach(res, j) {
        char provides[64];
        jstr(res, "provides", provides, sizeof(provides));
        if (!strstr(provides, "server")) continue;
        if (out->count >= PX_MAX_SERVERS) break;

        px_server_t *srv = &out->servers[out->count];
        memset(srv, 0, sizeof(*srv));
        jstr(res, "name", srv->name, sizeof(srv->name));
        jstr(res, "clientIdentifier", srv->client_id, sizeof(srv->client_id));
        jstr(res, "accessToken", srv->access_token, sizeof(srv->access_token));
        srv->owned = jbool(res, "owned");
        srv->presence = jbool(res, "presence");

        /* "local" on a connection only means it is a LAN address on the
         * *server's* network. It is only our network too when plex.tv sees
         * the same public IP for both of us. */
        srv->same_network = jbool(res, "publicAddressMatches");

        const cJSON *conns = cJSON_GetObjectItemCaseSensitive(res, "connections");
        const cJSON *c;
        /* Pass 1: local, plain HTTP to the LAN address. Cheapest for the
         * 3DS (no TLS handshake) and works when the server's "Secure
         * connections" setting is "Preferred" (the default).
         * When plex.tv doesn't think we share a network (it can be wrong,
         * e.g. when the server registered an IPv6 public address), local
         * addresses are still tried, but px_select_server() first checks
         * without a token that the machine answering is this server. */
        cJSON_ArrayForEach(c, conns) {
            if (!jbool(c, "local") || jbool(c, "relay") || jbool(c, "IPv6")) continue;
            char addr[64], uri[PX_MAX_URL];
            jstr(c, "address", addr, sizeof(addr));
            int port = (int)jnum(c, "port", 32400);
            if (!addr[0]) continue;
            snprintf(uri, sizeof(uri), "http://%s:%d", addr, port);
            add_conn(srv, uri, true, false);
        }
        /* Pass 2: local HTTPS (plex.direct), 3: remote direct, 4: relay */
        for (int pass = 2; pass <= 4; pass++) {
            cJSON_ArrayForEach(c, conns) {
                bool local = jbool(c, "local"), relay = jbool(c, "relay");
                if (jbool(c, "IPv6")) continue;
                if (pass == 2 && !(local && !relay)) continue;
                if (pass == 3 && !(!local && !relay)) continue;
                if (pass == 4 && !relay) continue;
                char uri[PX_MAX_URL];
                jstr(c, "uri", uri, sizeof(uri));
                add_conn(srv, uri, local, relay);
            }
        }
        if (srv->n_conns > 0) out->count++;
    }
    cJSON_Delete(j);

    /* plex.tv's publicAddressMatches is wrong for some setups (the host
     * registers an IPv6 public address, so it never "matches" from an
     * IPv4 LAN). Ask each server's plain-HTTP LAN address, briefly and
     * without a token, whether it is that server. */
    for (int i = 0; i < out->count; i++) {
        px_server_t *srv = &out->servers[i];
        if (srv->same_network) continue;
        /* Reconnecting at start-up only needs the saved server: probing
         * every other server's LAN address cost ~1 s each */
        if (s_probe_only_preferred && s_preferred_id[0] &&
            strcmp(srv->client_id, s_preferred_id) != 0) continue;
        bool tried = false;
        for (int k = 0; k < srv->n_conns; k++) {
            px_connection_t *c = &srv->conns[k];
            if (!c->local || c->relay || strncmp(c->uri, "http://", 7) != 0) continue;
            char machine[PX_MAX_ID] = "";
            tried = true;
            /* A LAN server answers in milliseconds; 1 s keeps the list quick */
            server_answers_timeout(c->uri, NULL, s->client_id, machine, sizeof(machine), 1);
            if (machine[0] && strcmp(machine, srv->client_id) == 0) {
                srv->same_network = true;
                log_write("PLEX: %s answers on the LAN at %s", srv->name, c->uri);
                break;
            }
        }
        /* The 3DS's Wi-Fi sometimes takes over a second to answer after
         * being idle (seen 2026-11-28: the host on the LAN timed
         * out once). Give the server we're about to use a second, longer
         * chance before treating it as remote. */
        if (tried && !srv->same_network && s_preferred_id[0] &&
            strcmp(srv->client_id, s_preferred_id) == 0) {
            for (int k = 0; k < srv->n_conns && !srv->same_network; k++) {
                px_connection_t *c = &srv->conns[k];
                if (!c->local || c->relay || strncmp(c->uri, "http://", 7) != 0) continue;
                char machine[PX_MAX_ID] = "";
                server_answers_timeout(c->uri, NULL, s->client_id, machine, sizeof(machine), 3);
                if (machine[0] && strcmp(machine, srv->client_id) == 0) {
                    srv->same_network = true;
                    log_write("PLEX: %s answers on the LAN at %s (second try)", srv->name, c->uri);
                }
            }
        }
        /* Not on our LAN: connecting can skip its local addresses instead
         * of waiting for them to time out again. */
        if (tried && !srv->same_network) srv->lan_probed = true;
    }
    return true;
}

static bool server_answers_timeout(const char *base, const char *token,
                                   const char *client_id, char *machine_out, int n,
                                   long timeout_s)
{
    char url[PX_MAX_URL + 32];
    snprintf(url, sizeof(url), "%s/identity", base);
    long code = 0;
    cJSON *j = http_json("GET", url, token, client_id, NULL, timeout_s, &code);
    if (!j) return false;
    if (machine_out) {
        const cJSON *mc = cJSON_GetObjectItemCaseSensitive(j, "MediaContainer");
        jstr(mc ? mc : j, "machineIdentifier", machine_out, n);
    }
    cJSON_Delete(j);
    return true;
}

static bool server_answers(const char *base, const char *token,
                           const char *client_id, char *machine_out, int n)
{
    return server_answers_timeout(base, token, client_id, machine_out, n, 5);
}

bool px_select_server(px_session_t *s, const px_server_t *server)
{
    const char *token = server->access_token[0] ? server->access_token : s->user_token;
    for (int i = 0; i < server->n_conns; i++) {
        const px_connection_t *c = &server->conns[i];
        log_write("PLEX: trying %s (local=%d relay=%d)", c->uri, c->local, c->relay);
        if (c->local && !server->same_network && server->lan_probed) {
            log_write("PLEX:   skipped, not on this network");
            continue;
        }
        if (c->local && !server->same_network) {
            /* Might be an unrelated device on our LAN with the same IP:
             * ask /identity without a token and compare machine ids before
             * sending the token anywhere. */
            char machine[PX_MAX_ID] = "";
            server_answers_timeout(c->uri, NULL, s->client_id, machine, sizeof(machine), 3);
            if (strcmp(machine, server->client_id) != 0) {
                log_write("PLEX:   skipped, not this server (id '%s')", machine);
                continue;
            }
        }
        if (server_answers(c->uri, token, s->client_id, NULL, 0)) {
            snprintf(s->server_url, sizeof(s->server_url), "%s", c->uri);
            snprintf(s->server_token, sizeof(s->server_token), "%s", token);
            snprintf(s->server_name, sizeof(s->server_name), "%s", server->name);
            snprintf(s->server_id, sizeof(s->server_id), "%s", server->client_id);
            s->server_local = c->local && !c->relay;
            s->has_server = true;
            log_write("PLEX: connected to %s via %s", server->name, c->uri);
            return true;
        }
    }
    set_error("Could not reach %s", server->name);
    return false;
}

bool px_ping_server(const px_session_t *s)
{
    if (!s->server_url[0]) return false;
    return server_answers(s->server_url, s->server_token, s->client_id, NULL, 0);
}

/* ── Library ───────────────────────────────────────────────────────── */

static px_item_type_t parse_type(const char *t)
{
    if (!strcmp(t, "movie"))   return PX_ITEM_MOVIE;
    if (!strcmp(t, "show"))    return PX_ITEM_SHOW;
    if (!strcmp(t, "season"))  return PX_ITEM_SEASON;
    if (!strcmp(t, "episode")) return PX_ITEM_EPISODE;
    if (!strcmp(t, "clip"))    return PX_ITEM_CLIP;
    return PX_ITEM_UNKNOWN;
}

static bool parse_metadata(const cJSON *m, px_item_t *it)
{
    memset(it, 0, sizeof(*it));
    jstr(m, "ratingKey", it->key, sizeof(it->key));
    if (!it->key[0]) return false; /* e.g. the "All episodes" pseudo-entry */

    char type[24];
    jstr(m, "type", type, sizeof(type));
    it->type = parse_type(type);
    jstr(m, "title", it->title, sizeof(it->title));
    it->year = (int)jnum(m, "year", 0);
    it->index = (int)jnum(m, "index", 0);
    it->parent_index = (int)jnum(m, "parentIndex", 0);
    it->duration_ms = jnum(m, "duration", 0);
    it->view_offset_ms = jnum(m, "viewOffset", 0);
    it->watched = jnum(m, "viewCount", 0) > 0;

    if (it->type == PX_ITEM_EPISODE)
        jstr(m, "grandparentTitle", it->subtitle, sizeof(it->subtitle));
    else if (it->type == PX_ITEM_SEASON)
        jstr(m, "parentTitle", it->subtitle, sizeof(it->subtitle));

    jstr(m, "thumb", it->thumb, sizeof(it->thumb));
    if (!it->thumb[0] && it->type == PX_ITEM_EPISODE)
        jstr(m, "grandparentThumb", it->thumb, sizeof(it->thumb));
    return true;
}

static void parse_container(const cJSON *json, px_item_list_t *out, int start)
{
    memset(out, 0, sizeof(*out));
    const cJSON *mc = cJSON_GetObjectItemCaseSensitive(json, "MediaContainer");
    if (!mc) return;

    out->start_index = start;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(mc, "Metadata");
    if (!arr) arr = cJSON_GetObjectItemCaseSensitive(mc, "Directory");
    const cJSON *m;
    cJSON_ArrayForEach(m, arr) {
        if (out->count >= PX_MAX_ITEMS) break;
        if (parse_metadata(m, &out->items[out->count])) out->count++;
    }
    out->total_count = (int)jnum(mc, "totalSize", out->count + start);
}

static cJSON *server_get(const px_session_t *s, const char *path_and_query)
{
    char url[PX_URL_BUF];
    snprintf(url, sizeof(url), "%s%s", s->server_url, path_and_query);
    long code = 0;
    return http_json("GET", url, s->server_token, s->client_id, NULL, 15, &code);
}

bool px_get_sections(const px_session_t *s, px_item_list_t *out)
{
    memset(out, 0, sizeof(*out));
    cJSON *j = server_get(s, "/library/sections");
    if (!j) return false;

    const cJSON *mc = cJSON_GetObjectItemCaseSensitive(j, "MediaContainer");
    const cJSON *dirs = mc ? cJSON_GetObjectItemCaseSensitive(mc, "Directory") : NULL;
    const cJSON *d;
    cJSON_ArrayForEach(d, dirs) {
        char type[24];
        jstr(d, "type", type, sizeof(type));
        /* Video libraries only. Music and photos are out of scope for now. */
        if (strcmp(type, "movie") && strcmp(type, "show")) continue;
        if (out->count >= PX_MAX_ITEMS) break;
        px_item_t *it = &out->items[out->count++];
        memset(it, 0, sizeof(*it));
        it->type = PX_ITEM_SECTION;
        jstr(d, "key", it->key, sizeof(it->key));
        jstr(d, "title", it->title, sizeof(it->title));
        snprintf(it->subtitle, sizeof(it->subtitle), "%s",
                 strcmp(type, "movie") == 0 ? "Movies" : "TV Shows");
        jstr(d, "thumb", it->thumb, sizeof(it->thumb));
    }
    out->total_count = out->count;
    cJSON_Delete(j);
    return true;
}

bool px_get_children(const px_session_t *s, const px_item_t *parent,
                     int start, int limit, px_item_list_t *out)
{
    char path[256];
    if (parent->type == PX_ITEM_SECTION)
        snprintf(path, sizeof(path),
                 "/library/sections/%s/all?sort=titleSort"
                 "&X-Plex-Container-Start=%d&X-Plex-Container-Size=%d",
                 parent->key, start, limit);
    else
        snprintf(path, sizeof(path),
                 "/library/metadata/%s/children"
                 "?X-Plex-Container-Start=%d&X-Plex-Container-Size=%d",
                 parent->key, start, limit);

    cJSON *j = server_get(s, path);
    if (!j) return false;
    parse_container(j, out, start);
    cJSON_Delete(j);
    return true;
}

bool px_get_on_deck(const px_session_t *s, px_item_list_t *out)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/library/onDeck?X-Plex-Container-Start=0&X-Plex-Container-Size=%d",
             PX_MAX_ITEMS);
    cJSON *j = server_get(s, path);
    if (!j) return false;
    parse_container(j, out, 0);
    out->total_count = out->count;
    cJSON_Delete(j);
    return true;
}

bool px_search(const px_session_t *s, const char *query, px_item_list_t *out)
{
    memset(out, 0, sizeof(*out));
    char *q = url_escape(query);
    if (!q) return false;
    char path[512];
    snprintf(path, sizeof(path), "/hubs/search?query=%s&limit=15", q);
    curl_free(q);

    cJSON *j = server_get(s, path);
    if (!j) return false;

    const cJSON *mc = cJSON_GetObjectItemCaseSensitive(j, "MediaContainer");
    const cJSON *hubs = mc ? cJSON_GetObjectItemCaseSensitive(mc, "Hub") : NULL;
    const cJSON *hub;
    cJSON_ArrayForEach(hub, hubs) {
        const char *lists[] = {"Metadata", "Directory"};
        for (int l = 0; l < 2; l++) {
            const cJSON *arr = cJSON_GetObjectItemCaseSensitive(hub, lists[l]);
            const cJSON *m;
            cJSON_ArrayForEach(m, arr) {
                if (out->count >= PX_MAX_ITEMS) break;
                px_item_t *it = &out->items[out->count];
                if (parse_metadata(m, it) &&
                    (px_item_is_playable(it) || px_item_is_container(it)))
                    out->count++;
            }
        }
    }
    out->total_count = out->count;
    cJSON_Delete(j);
    return true;
}

/* ── Playback ──────────────────────────────────────────────────────── */

/*
 * The universal transcoder picks its output from a client profile. An
 * unknown product gets the "Generic" profile, which for protocol=http
 * would hand us Matroska. X-Plex-Client-Profile-Extra overrides that:
 * force MPEG-TS + H.264 + AAC, and cap the H.264 level/size so the New
 * 3DS hardware decoder (MVD) can handle it.
 *
 * GUESS: exact limitation names below follow the profile syntax used by
 * other third-party Plex clients; verify against a real server log
 * (Settings > Troubleshooting > Logs, look for "Transcode" lines).
 */
static void build_profile_extra(const px_stream_opts_t *o, char *out, int n)
{
    snprintf(out, n,
        "add-transcode-target(type=videoProfile&context=streaming&protocol=hls"
            "&container=mpegts&videoCodec=h264&audioCodec=aac)"
        "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound"
            "&name=video.level&value=31)"
        "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound"
            "&name=video.width&value=%d)"
        "+add-limitation(scope=videoCodec&scopeName=h264&type=upperBound"
            "&name=video.height&value=%d)"
        "+add-limitation(scope=videoCodec&scopeName=h264&type=match"
            "&name=video.profile&list=baseline|constrained baseline)"
        "+add-limitation(scope=videoAudioCodec&scopeName=aac&type=upperBound"
            "&name=audio.channels&value=2)",
        o->max_width, o->max_height);
}

/*
 * Request variants, tried in order until the server's decision endpoint
 * accepts one. v0.1.2 and v0.1.3 got an instant HTTP 400 from two
 * different servers for every variant that shared the same parameter
 * set, so the variants now differ in their parameters, not just profile
 * and platform:
 *   full    - everything this client wants (custom profile, Baseline)
 *   web     - shaped like a Plex Web request
 *   plexapi - the minimal set python-plexapi's getStreamURL() sends
 *   bare    - path + protocol only
 * debug.log records which one the server accepted.
 */
typedef enum { PXQ_FULL, PXQ_WEB, PXQ_PLEXAPI, PXQ_GENERIC, PXQ_BARE } px_qstyle_t;

typedef struct {
    const char *name;
    px_qstyle_t style;
    bool min_headers;   /* drop the X-Plex-Platform/Product/Device headers */
} px_mode_t;

/* Found from the server log (v0.1.5): Plex has no fallback profile. A
 * transcode request from an unknown platform ("Nintendo 3DS") fails with
 * "unable to find a matching profile" -> bare HTTP 400, and the
 * X-Plex-Platform *header* wins over the query. So transcode requests go
 * out without our identity headers and say X-Plex-Platform=Chrome, which
 * maps to Plex's built-in "Web" profile; the profile extra then narrows it
 * down to what the 3DS can decode. */
static const px_mode_t k_modes[] = {
    { "full",       PXQ_FULL,    true },
    { "web",        PXQ_WEB,     true },
    { "generic",    PXQ_GENERIC, true },
    { "plexapi",    PXQ_PLEXAPI, true },
};
#define PX_MODE_COUNT (int)(sizeof(k_modes) / sizeof(k_modes[0]))
#define PX_MODE_FALLBACK 1     /* web: used for /start if all decisions fail */
static int s_good_mode = -1;   /* remembered for the rest of the session */

static int build_transcode_query(const px_session_t *s, const px_item_t *item,
                                 int64_t offset_ms, const px_stream_opts_t *o,
                                 const px_mode_t *mode,
                                 const char *tsession, char *out, int n)
{
    char path[96], profile[1024];
    snprintf(path, sizeof(path), "/library/metadata/%s", item->key);
    build_profile_extra(o, profile, sizeof(profile));

    char *e_path = url_escape(path);
    char *e_prof = url_escape(profile);
    char *e_cid  = url_escape(s->client_id);
    char *e_tok  = url_escape(s->server_token);
    char *e_prod = url_escape(PLEX_PRODUCT);
    char *e_plat = url_escape(PLEX_PLATFORM);
    const char *loc = s->server_local ? "lan" : "wan";
    long long off = (long long)(offset_ms / 1000);
    int kbps = o->video_kbps + o->audio_kbps;
    int len = 0;

#define S(x) ((x) ? (x) : "")
    switch (mode->style) {
    case PXQ_FULL:
        len = snprintf(out, n,
            "hasMDE=1&path=%s&mediaIndex=0&partIndex=0&protocol=hls&fastSeek=1"
            "&directPlay=0&directStream=0&directStreamAudio=0"
            "&videoResolution=%dx%d&maxVideoBitrate=%d&videoQuality=100"
            "&audioBoost=100&offset=%lld&subtitles=%s&copyts=0&location=%s"
            "&session=%s&X-Plex-Session-Identifier=%s"
            "&X-Plex-Client-Identifier=%s&X-Plex-Product=%s"
            "&X-Plex-Version=" APP_VERSION "&X-Plex-Platform=Chrome"
            "&X-Plex-Client-Profile-Extra=%s&X-Plex-Token=%s",
            S(e_path), o->max_width, o->max_height, kbps, off,
            o->burn_subtitles ? "burn" : "none", loc, tsession,
            s_play_id[0] ? s_play_id : tsession,
            S(e_cid), S(e_prod), S(e_prof), S(e_tok));
        break;
    case PXQ_WEB:
        len = snprintf(out, n,
            "hasMDE=1&path=%s&mediaIndex=0&partIndex=0&protocol=hls&fastSeek=1"
            "&directPlay=0&directStream=1&directStreamAudio=1"
            "&subtitleSize=100&audioBoost=100&location=%s&addDebugOverlay=0"
            "&autoAdjustQuality=0&mediaBufferSize=102400&session=%s"
            "&subtitles=%s&copyts=1&offset=%lld"
            "&videoResolution=%dx%d&maxVideoBitrate=%d&videoQuality=100"
            "&X-Plex-Client-Identifier=%s&X-Plex-Product=%s"
            "&X-Plex-Version=" APP_VERSION "&X-Plex-Platform=Chrome"
            "&X-Plex-Token=%s",
            S(e_path), loc, tsession, o->burn_subtitles ? "burn" : "auto", off,
            o->max_width, o->max_height, kbps, S(e_cid), S(e_prod), S(e_tok));
        break;
    case PXQ_PLEXAPI:
        len = snprintf(out, n,
            "path=%s&mediaIndex=0&X-Plex-Platform=Chrome&maxVideoBitrate=%d"
            "&videoResolution=%dx%d&protocol=hls&offset=%lld&copyts=1"
            "&session=%s&X-Plex-Client-Identifier=%s&X-Plex-Token=%s",
            S(e_path), kbps, o->max_width, o->max_height, off, tsession,
            S(e_cid), S(e_tok));
        break;
    case PXQ_GENERIC:
        len = snprintf(out, n,
            "path=%s&mediaIndex=0&partIndex=0&protocol=hls&maxVideoBitrate=%d"
            "&videoResolution=%dx%d&offset=%lld&session=%s"
            "&X-Plex-Client-Profile-Name=Generic&X-Plex-Product=Plex%%20Web"
            "&X-Plex-Platform=Chrome&X-Plex-Client-Identifier=%s&X-Plex-Token=%s",
            S(e_path), kbps, o->max_width, o->max_height, off, tsession,
            S(e_cid), S(e_tok));
        break;
    case PXQ_BARE:
        len = snprintf(out, n, "path=%s&protocol=hls&session=%s&X-Plex-Token=%s",
                       S(e_path), tsession, S(e_tok));
        break;
    }
#undef S

    curl_free(e_path); curl_free(e_prof); curl_free(e_cid);
    curl_free(e_tok); curl_free(e_prod); curl_free(e_plat);
    return len;
}

/* Ask /decision about one variant. 1 = accepted, 0 = request rejected
 * (try the next variant), -1 = server says this item cannot play. */
static int try_decision(const px_session_t *s, const char *query)
{
    char *durl = malloc(PX_URL_BUF + PX_MAX_URL);
    if (!durl) return 0;
    snprintf(durl, PX_URL_BUF + PX_MAX_URL,
             "%s/video/:/transcode/universal/decision?%s", s->server_url, query);
    long code = 0;
    cJSON *j = http_json("GET", durl, s->server_token, s->client_id, NULL, 20, &code);
    s_min_headers = false;
    free(durl);
    if (!j) return 0;

    const cJSON *mc = cJSON_GetObjectItemCaseSensitive(j, "MediaContainer");
    int64_t gcode = jnum(mc, "generalDecisionCode", 0);
    int64_t tcode = jnum(mc, "transcodeDecisionCode", 0);
    char text[128], ttext[128];
    jstr(mc, "generalDecisionText", text, sizeof(text));
    jstr(mc, "transcodeDecisionText", ttext, sizeof(ttext));
    log_write("PLEX: decision general=%lld '%s' transcode=%lld '%s'",
              (long long)gcode, text, (long long)tcode, ttext);
    cJSON_Delete(j);
    /* 1000-1999 are success codes; 2000+ means it cannot play */
    if (gcode >= 2000) {
        set_error("%s", (tcode >= 4000 && ttext[0]) ? ttext : text);
        /* 4010 = server's simultaneous-transcode limit. Usually our own
         * previous transcode (just stopped on seek) is still shutting
         * down, so the caller waits and asks again. */
        return (tcode == 4010) ? -2 : -1;
    }
    return 1;
}

bool px_build_stream_url(const px_session_t *s, const px_item_t *item,
                         int64_t offset_ms, const px_stream_opts_t *opts,
                         char *url_out, int url_len,
                         char *session_out, int session_len)
{
    char *query = malloc(PX_URL_BUF);
    if (!query) return false;

    int first = (s_good_mode >= 0) ? s_good_mode : 0;
    int chosen = -1;
    /* A seek passes in the session it is replacing. Reusing it makes Plex
     * swap the running transcode for the new one instead of counting a
     * second transcode against the server's limit (code 4010). */
    bool reuse = session_out[0] != '\0';
    for (int m = first; m < PX_MODE_COUNT; m++) {
        if (!reuse || m != first)
            snprintf(session_out, session_len, "3ds-%08lx%04lx",
                     (unsigned long)(svcGetSystemTick() & 0xFFFFFFFF),
                     (unsigned long)(rand() & 0xFFFF));
        int qlen = build_transcode_query(s, item, offset_ms, opts, &k_modes[m],
                                         session_out, query, PX_URL_BUF);
        if (qlen <= 0 || qlen >= PX_URL_BUF) continue;

        int r = 0;
        for (int attempt = 0; attempt < 8; attempt++) {
            s_min_headers = k_modes[m].min_headers;
            r = try_decision(s, query);
            if (r != -2) break;
            log_write("PLEX: transcode limit reached, retrying (%d)", attempt + 1);
            svcSleepThread(1500000000LL);
        }
        log_write("PLEX: mode %s -> %s", k_modes[m].name,
                  r > 0 ? "accepted" : (r < 0 ? "cannot play" : "rejected"));
        if (r < 0) {
            if (r == -2)
                set_error("Plex is busy with other videos (transcode limit). "
                          "Stop one, or raise the limit in Plex settings > Transcoder.");
            free(query);
            return false;
        }
        if (r > 0) { chosen = m; break; }
    }

    if (chosen < 0) {
        /* Every decision was rejected. Try /start with the plainest
         * variant anyway; the player will report the HTTP status. */
        chosen = PX_MODE_FALLBACK;
        log_write("PLEX: all decisions rejected, trying start with mode %s",
                  k_modes[chosen].name);
        build_transcode_query(s, item, offset_ms, opts, &k_modes[chosen],
                              session_out, query, PX_URL_BUF);
    } else {
        s_good_mode = chosen;
    }

    int n = snprintf(url_out, url_len, "%s/video/:/transcode/universal/start.m3u8?%s",
                     s->server_url, query);
    free(query);
    return n > 0 && n < url_len;
}

void px_stop_transcode(const px_session_t *s, const char *tsession)
{
    if (!tsession || !tsession[0] || !s->server_url[0]) return;
    char path[160];
    snprintf(path, sizeof(path), "/video/:/transcode/universal/stop?session=%s", tsession);
    cJSON *j = server_get(s, path);
    if (j) cJSON_Delete(j);
}

void px_report_timeline(const px_session_t *s, const px_item_t *item,
                        px_play_state_t state, int64_t time_ms,
                        const char *tsession)
{
    static const char *names[] = {"playing", "paused", "stopped"};
    char path[768];
    /* The dashboard pairs a player's timeline with its transcode by the
     * session identifier, and looks the player up with the same platform
     * profile the transcode used. Without these (v0.1.9 and earlier) Plex
     * listed the 3DS as "Direct Play" with no transcode info. */
    char *e_prod = url_escape(PLEX_PRODUCT);
    char *e_dev  = url_escape(PLEX_DEVICE);
    char *e_cid  = url_escape(s->client_id);
    snprintf(path, sizeof(path),
             "/:/timeline?ratingKey=%s&key=%%2Flibrary%%2Fmetadata%%2F%s"
             "&state=%s&time=%lld&playbackTime=%lld&duration=%lld&hasMDE=1"
             "&X-Plex-Session-Identifier=%s&X-Plex-Client-Identifier=%s"
             "&X-Plex-Product=%s&X-Plex-Version=" APP_VERSION
             "&X-Plex-Platform=Chrome&X-Plex-Device-Name=%s",
             item->key, item->key, names[state],
             (long long)time_ms, (long long)time_ms, (long long)item->duration_ms,
             s_play_id[0] ? s_play_id : ((tsession && tsession[0]) ? tsession : ""),
             e_cid ? e_cid : "",
             e_prod ? e_prod : "", e_dev ? e_dev : "");
    curl_free(e_prod); curl_free(e_dev); curl_free(e_cid);
    s_min_headers = true;
    cJSON *j = server_get(s, path);
    s_min_headers = false;
    if (j) cJSON_Delete(j);
}

void px_image_url(const px_session_t *s, const char *thumb, int w, int h,
                  char *url_out, int url_len)
{
    char *e_thumb = url_escape(thumb);
    char *e_tok = url_escape(s->server_token);
    snprintf(url_out, url_len,
             "%s/photo/:/transcode?width=%d&height=%d&minSize=0&upscale=1"
             "&format=jpeg&url=%s&X-Plex-Token=%s",
             s->server_url, w, h, e_thumb ? e_thumb : "", e_tok ? e_tok : "");
    curl_free(e_thumb);
    curl_free(e_tok);
}
