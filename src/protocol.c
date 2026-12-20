/*
 * WebSDR Server — WebSocket protocol handler
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>

#include <libwebsockets.h>
#include <curl/curl.h>

#include "websdr.h"

extern struct websdr_config *g_config;


/* Server-side geo fallback for anonymous listeners.
 * If the client did not send a name (username empty), look up the peer IP in
 * ipwho.is (free HTTPS, no key) exactly once per IP and cache the result in
 * cli->geo / cli->geo_ip. The users list is rendered from cli->username, so
 * this makes anonymous listeners show "RU,City" instead of "unknown"/empty,
 * independent of the client's own geo lookup or ad blockers. */
struct geo_write_ctx { char *buf; size_t cap; size_t *used; };
static size_t geo_write_cb(char *ptr, size_t size, size_t nmemb, void *udata) {
    struct geo_write_ctx *c = (struct geo_write_ctx *)udata;
    size_t n = size * nmemb;
    size_t room = c->cap - *c->used;
    if (n > room) n = room;
    memcpy(c->buf + *c->used, ptr, n);
    *c->used += n;
    return size * nmemb;
}

/* Real client IP: behind the caddy reverse proxy every peer is 127.0.0.1,
 * so read the X-Forwarded-For header added by caddy (first entry = client).
 * Falls back to the socket peer (direct/non-proxied connections). */
static void client_ip(struct client *cli, char *out, size_t outsz) {
    if (!cli) { if (outsz) out[0] = 0; return; }
    if (cli->client_ip_str[0]) {
        strncpy(out, cli->client_ip_str, outsz - 1);
        out[outsz - 1] = 0;
    } else if (cli->wsi) {
        lws_get_peer_simple(cli->wsi, out, outsz);
    } else {
        out[0] = 0;
    }
}

const char *server_geo_name(struct client *cli) {
    if (!cli || !cli->wsi) return cli ? cli->username : "";
    if (cli->username[0]) return cli->username;      /* explicit name wins */

    char ip[64] = "";
    client_ip(cli, ip, sizeof(ip));
    if (!ip[0] || strcmp(ip, "::1") == 0 || strcmp(ip, "127.0.0.1") == 0)
        return cli->username;

    /* Cache per IP: once resolved for this peer, reuse it. */
    if (cli->geo_ip[0] && strcmp(cli->geo_ip, ip) == 0)
        return cli->geo[0] ? cli->geo : cli->username;

    cli->geo[0] = 0;
    strncpy(cli->geo_ip, ip, sizeof(cli->geo_ip) - 1);

    CURL *curl = curl_easy_init();
    if (!curl) return cli->username;

    char url[160];
    snprintf(url, sizeof(url), "https://ipwho.is/%s", ip);

    char buf[2048];
    size_t used = 0;
    struct geo_write_ctx wctx = { buf, sizeof(buf), &used };
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, geo_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || used == 0) return cli->username;
    buf[used < sizeof(buf) ? used : sizeof(buf) - 1] = 0;

    /* {"country_code":"RU","city":"Yaroslavl",...} — parse the two fields. */
    char *cc = strstr(buf, "\"country_code\":\"");
    char *ct = strstr(buf, "\"city\":\"");
    if (cc && ct) {
        char country[8] = "", city[48] = "";
        cc += strlen("\"country_code\":\"");
        int k = 0;
        while (*cc && *cc != '"' && k < (int)sizeof(country) - 1) country[k++] = *cc++;
        country[k] = 0;
        ct += strlen("\"city\":\"");
        k = 0;
        while (*ct && *ct != '"' && k < (int)sizeof(city) - 1) city[k++] = *ct++;
        city[k] = 0;
        if (country[0]) {
            snprintf(cli->geo, sizeof(cli->geo), "%s%s%s",
                     country, city[0] ? "," : "", city);
            return cli->geo;
        }
    }
    return cli->username;
}

static void visitor_log(struct client *cli, const char *bandname);

static void handle_waterparam(struct client *cli, const char *params) {
    char *band_name = NULL;
    int zoom = 0, start = 0, width = 0, slow = 0;
    int zoom_seen = 0, start_seen = 0;

    char *tmp = strdup(params);
    char *token = strtok(tmp, "&");
    while (token) {
        if (strncmp(token, "band=", 5) == 0)
            band_name = strdup(token + 5);
        else if (strncmp(token, "zoom=", 5) == 0) {
            zoom = atoi(token + 5); zoom_seen = 1;
        } else if (strncmp(token, "start=", 6) == 0) {
            start = atoi(token + 6); start_seen = 1;
        }
        else if (strncmp(token, "width=", 6) == 0)
            width = atoi(token + 6);
        else if (strncmp(token, "slow=", 5) == 0)
            slow = atoi(token + 5);
        token = strtok(NULL, "&");
    }
    (void)width;
    (void)slow;

    /* The client sends zoom/start changes WITHOUT "band=" (websdr-waterfall.js):
     *   zoomchange() ->  a.e("GET /~~waterparam?zoom="+a.b+"&start="+a.c)
     *   L()/setzoom() -> this.e("GET /~~waterparam?zoom="+f+"&start="+d)
     * while the initial/subscribe request carries band=. So a band-less
     * request must apply to the client's CURRENT band: update zoom/start,
     * reset the per-client delta baseline, re-send the position control. */
    if (!band_name) {
        /* zoom/start update for the current band (client omits band=) */
        if (!cli->band) { free(band_name); free(tmp); return; }
        if (zoom_seen) cli->zoom = zoom;
        if (start_seen) cli->start = start;
        memset(cli->prev_line, 0, WATERFALL_WIDTH);
        client_send_waterfall_control(cli);
        fprintf(stderr, "[proto] client zoom=%d start=%d band=%s\n",
                cli->zoom, cli->start, cli->band->name);
        free(band_name);
        free(tmp);
        return;
    }

    if (band_name && g_config) {
        client_remove_from_band(cli);

        /* The client (websdr-base.js) uses the band INDEX, not the name:
         *   var band=0;  ...  ws://host/~~waterstream0
         *   GET /~~waterparam?band=0&zoom=...
         * so parse "band=" as a numeric index first, falling back to a
         * name match for any hand-written config that still sends names. */
        int band_idx = -1;
        char *end = NULL;
        long idx = strtol(band_name, &end, 10);
        if (end && *end == '\0' && idx >= 0 && idx < g_config->nbands) {
            band_idx = (int)idx;
        } else {
            for (int i = 0; i < g_config->nbands; i++)
                if (strcmp(g_config->bands[i].name, band_name) == 0) { band_idx = i; break; }
        }

        if (band_idx >= 0) {
            struct band *b = &g_config->bands[band_idx];
            cli->band = b;
            if (zoom_seen) cli->zoom = zoom;
            if (start_seen) cli->start = start;
            cli->waterfall_active = true;
            client_add_to_band(cli, b);
            visitor_log(cli, b->name);
            /* each client's format-9 delta baseline is per-client (they can be
             * on different zoom/start), so reset it on band/zoom/start change */
            memset(cli->prev_line, 0, WATERFALL_WIDTH);
            client_send_waterfall_control(cli);
            fprintf(stderr, "[proto] client -> band[%d]=%s, zoom %d, start %d\n",
                    band_idx, b->name, zoom, start);
        }
    }

    free(band_name);
    free(tmp);
}

static void handle_soundparam(struct client *cli, const char *params) {
    char *freq_s = NULL, *band_s = NULL, *lo_s = NULL, *hi_s = NULL,
         *mode_s = NULL, *mute_s = NULL, *name_s = NULL, *ctcss_s = NULL;
    char *agc_s = NULL, *agcgain_s = NULL, *agcknee_s = NULL;
    char *tmp = strdup(params);
    char *token = strtok(tmp, "&");
    while (token) {
        if (strncmp(token, "f=", 2) == 0) {
            free(freq_s); freq_s = strdup(token + 2);
        } else if (strncmp(token, "band=", 5) == 0) {
            free(band_s); band_s = strdup(token + 5);
        } else if (strncmp(token, "lo=", 3) == 0) {
            free(lo_s); lo_s = strdup(token + 3);
        } else if (strncmp(token, "hi=", 3) == 0) {
            free(hi_s); hi_s = strdup(token + 3);
        } else if (strncmp(token, "mode=", 5) == 0) {
            free(mode_s); mode_s = strdup(token + 5);
        } else if (strncmp(token, "mute=", 5) == 0) {
            free(mute_s); mute_s = strdup(token + 5);
        } else if (strncmp(token, "name=", 5) == 0) {
            free(name_s); name_s = strdup(token + 5);
        } else if (strncmp(token, "ctcss=", 6) == 0) {
            free(ctcss_s); ctcss_s = strdup(token + 6);
        } else if (strncmp(token, "agc=", 4) == 0) {
            free(agc_s); agc_s = strdup(token + 4);
        } else if (strncmp(token, "agcgain=", 8) == 0) {
            free(agcgain_s); agcgain_s = strdup(token + 8);
        } else if (strncmp(token, "rfgain=", 7) == 0) {
            free(agcgain_s); agcgain_s = strdup(token + 7);
        } else if (strncmp(token, "agcknee=", 8) == 0) {
            free(agcknee_s); agcknee_s = strdup(token + 8);
        }
        token = strtok(NULL, "&");
    }

    /* The client sends name= with every sound param (the users list renders
     * it; anonymous stays empty). It is URL-encoded by the client, so decode
     * %XX escapes and '+' back to space before storing. */
    if (name_s) {
        char *d = cli->username;
        int di = 0;
        for (char *s = name_s; *s && di < (int)sizeof(cli->username) - 1; s++) {
            if (*s == '%' && s[1] && s[2]) {
                int hexv = 0;
                for (int k = 1; k <= 2; k++) {
                    char c = s[k];
                    int v = (c >= '0' && c <= '9') ? c - '0'
                          : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                          : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
                    if (v < 0) { hexv = -1; break; }
                    hexv = hexv * 16 + v;
                }
                if (hexv >= 0) { d[di++] = (char)hexv; s += 2; continue; }
            }
            d[di++] = (*s == '+') ? ' ' : *s;
        }
        d[di] = 0;
    }

    /* Server-side geo for anonymous listeners: resolved ONCE per peer when
     * the client first sends ~~param (not in ~`othersjj` — a blocking curl
     * there would stall the lws service loop and kill audio flushing). */
    if (!cli->username[0]) server_geo_name(cli);

    /* mute may come alone (toggle) — apply it even without a band change */
    if (mute_s) {
        cli->muted = (atoi(mute_s) != 0);
        fprintf(stderr, "[audio] client mute=%d\n", cli->muted ? 1 : 0);
    }

    /* CTCSS notch on/off (may come alone too). The server-side FM demod uses
     * the per-band ctcss_freq from the config; the client only toggles. */
    if (ctcss_s) {
        cli->ctcss_enabled = (atoi(ctcss_s) != 0);
        fprintf(stderr, "[audio] client ctcss=%d\n", cli->ctcss_enabled ? 1 : 0);
    }

    /* Server-side AGC mode / manual gain / noise-floor knee (may come alone). */
    if (agc_s || agcgain_s || agcknee_s) {
        pthread_mutex_lock(&cli->audio_mutex);
        if (agc_s) {
            if (strcasecmp(agc_s, "off") == 0 || strcmp(agc_s, "0") == 0)
                cli->agc_mode = AGC_MODE_OFF;
            else if (strcasecmp(agc_s, "fast") == 0 || strcmp(agc_s, "1") == 0)
                cli->agc_mode = AGC_MODE_FAST;
            else if (strcasecmp(agc_s, "med") == 0 || strcasecmp(agc_s, "medium") == 0 || strcmp(agc_s, "2") == 0)
                cli->agc_mode = AGC_MODE_MED;
            else if (strcasecmp(agc_s, "slow") == 0 || strcmp(agc_s, "3") == 0)
                cli->agc_mode = AGC_MODE_SLOW;
        }
        if (agcgain_s) {
            float g = (float)atof(agcgain_s);
            if (g < -60.0f) g = -60.0f;
            if (g >  60.0f) g =  60.0f;
            cli->agc_gain_db = g;
        }
        if (agcknee_s) {
            float k = (float)atof(agcknee_s);
            if (k <  0.0f) k =  0.0f;
            if (k > 24.0f) k = 24.0f;
            cli->agc_knee_db = k;
            cli->agc_knee_set = true;
        }
        pthread_mutex_unlock(&cli->audio_mutex);
        fprintf(stderr, "[audio] client agc=%d gain=%.1f dB knee=%.1f dB\n",
                cli->agc_mode, cli->agc_gain_db,
                cli->agc_knee_set ? cli->agc_knee_db : 12.0f);
    }

    if (band_s && g_config) {
        /* band addressed by numeric index (like waterfall), name fallback */
        int band_idx = -1;
        char *end = NULL;
        long idx = strtol(band_s, &end, 10);
        if (end && *end == '\0' && idx >= 0 && idx < g_config->nbands) {
            band_idx = (int)idx;
        } else {
            for (int i = 0; i < g_config->nbands; i++)
                if (strcmp(g_config->bands[i].name, band_s) == 0) { band_idx = i; break; }
        }

        if (band_idx >= 0) {
            struct band *b = &g_config->bands[band_idx];
            if (cli->band != b) {
                client_remove_from_band(cli);
                /* Drop any audio frames already queued for the OLD band: the
                 * pacer holds the old band's lock during flush, so after
                 * client_remove_from_band it can no longer enqueue for this
                 * client on the old band. Without this, already-encoded old
                 * band audio keeps playing after the switch. */
                client_free_outq(cli);
                cli->band = b;
                client_add_to_band(cli, b);
            }
            cli->freq = freq_s ? atof(freq_s) : b->centerfreq;
            cli->lo_filter = lo_s ? (int)(atof(lo_s) * 1000.0) : 300;
            cli->hi_filter = hi_s ? (int)(atof(hi_s) * 1000.0) : 2700;
            cli->mode = mode_s ? atoi(mode_s) : 0;
            cli->audio_active = true;
            if (!cli->audio.fir)
                audio_init(cli, b->samplerate);
            audio_reconfigure(cli, b->samplerate, band_eff_center(b));
            visitor_log(cli, b->name);
            fprintf(stderr, "[audio] client band=%s f=%.1f mode=%d lo=%d hi=%d\n",
                    b->name, cli->freq, cli->mode, cli->lo_filter, cli->hi_filter);
        }
    }

    free(freq_s); free(band_s); free(lo_s); free(hi_s); free(mode_s);
    free(mute_s);
    free(agc_s); free(agcgain_s); free(agcknee_s);
    free(ctcss_s);
    free(name_s);
    free(tmp);
}

/* Visitor log: one line per interesting event:  date|ip|name|band
 * Format: YYYY-MM-DD HH:MM:SS|IP|NAME|BAND
 * Rotates (rename to .1) once the file exceeds g_config->visitorsmax. */
static void visitor_log(struct client *cli, const char *bandname) {
    if (!g_config || !g_config->visitors) return;
    if (!cli) return;

    char ip[64] = "?";
    client_ip(cli, ip, sizeof(ip));

    char name[64] = "";
    {
        int i, j = 0;
        for (i = 0; cli->username[i] && j < (int)sizeof(name) - 1; i++) {
            char c = cli->username[i];
            if (c == '|' || c == '\n' || c == '\r') c = (char)32;
            name[j++] = c;
        }
        name[j] = 0;
    }

    const char *bn = bandname ? bandname : (cli->band ? cli->band->name : "-");
    if (bn[0] == 0) bn = "-";

    /* Dedup: log only the first appearance (IP+name+band) and changes.
     * Repeated identical facts (every ~~param / waterparam tick) are skipped. */
    if (strcmp(cli->vis_ip, ip) == 0 &&
        strcmp(cli->vis_name, name) == 0 &&
        strcmp(cli->vis_band, bn) == 0)
        return;

    strncpy(cli->vis_ip, ip, sizeof(cli->vis_ip) - 1);
    strncpy(cli->vis_name, name, sizeof(cli->vis_name) - 1);
    strncpy(cli->vis_band, bn, sizeof(cli->vis_band) - 1);

    char ts[32];
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", tm);

    const char *path = g_config->visitorsfile;
    long max = g_config->visitorsmax > 0 ? g_config->visitorsmax : 2L*1024*1024;

    /* Лимит размера: при превышении visitorsmax файл УСЕКАЕТСЯ (truncate)
     * и начинает писаться заново — вместо переименования в .1. Так всегда
     * один файл ограниченного размера, не копятся архивы. */
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > max)
        fclose(fopen(path, "w"));

    FILE *fp = fopen(path, "a");
    if (!fp) return;
    fprintf(fp, "%s|%s|%s|%s\n", ts, ip, name, bn);
    fclose(fp);
}

void protocol_handle_message(struct client *cli, const uint8_t *data, size_t len) {
    char msg[4096];
    if (len >= sizeof(msg)) return;
    memcpy(msg, data, len);
    msg[len] = '\0';

    if (strncmp(msg, "GET /~~waterparam", 17) == 0) {
        char *q = strchr(msg, '?');
        if (q) handle_waterparam(cli, q + 1);
    } else if (strncmp(msg, "GET /~~param", 12) == 0) {
        char *q = strchr(msg, '?');
        if (q) handle_soundparam(cli, q + 1);
    }
}
