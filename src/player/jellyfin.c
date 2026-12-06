// GTA6-FM: Jellyfin music source.
// Reads /data/gta6-fm/jellyfin.txt, asks the Jellyfin server for a list of audio items and turns each one into a
// playlist entry "Artist - Title=http://server/Audio/<id>/stream.mp3?...". Jellyfin transcodes every track to a plain
// MP3 over HTTP, so the existing stream player (stream.c, dr_mp3) plays it and moves on when the server closes the
// connection at the end of the track. The tracks show up as the "Jellyfin" folder.
//
//   url=http://192.168.1.10:8096   server address: plain http, use the IP (only public DNS via 8.8.8.8 is used)
//   api_key=<key>                  Dashboard -> API Keys
//   user=<name>                    optional: which user's library/playlists (default: first user)
//   playlist=<name>                optional: play one playlist (name search) instead of the whole library
//   parent_id=<id>                 optional: any Jellyfin item id (playlist, album, artist, library folder)
//   genre=<name>                   optional: only this genre (whole-library mode)
//   limit=0                        max tracks to load (0 = all, up to 4096)
//   bitrate=192                    transcode bitrate in kbps
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "jellyfin.h"
#include "stream.h"

#ifndef JF_CFG
#define JF_CFG "/data/gta6-fm/jellyfin.txt"
#endif
#define CFG JF_CFG

static void (*g_log)(const char *fmt, ...);
static char g_base[256], g_key[128], g_auth[256];

// ---- tiny JSON walker: enough for Jellyfin's {"Items":[{...},{...}]} ----

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    return p;
}

// Parses a JSON string at p (pointing at the opening quote). Writes up to n-1 bytes of UTF-8 to out (if out).
// Returns the pointer after the closing quote, or NULL.
static const char *json_str(const char *p, char *out, size_t n) {
    if (*p != '"') return NULL;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        unsigned c = (unsigned char)*p++;
        if (c == '\\') {
            char e = *p++;
            if (!e) return NULL;
            switch (e) {
            case 'n': case 'r': case 't': case 'b': case 'f': c = ' '; break;
            case 'u': {
                unsigned v = 0;
                for (int i = 0; i < 4; i++) {
                    char h = *p++;
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    else return NULL;
                }
                if (v >= 0xD800 && v <= 0xDFFF) { // surrogate half: skip the low half if present
                    if (p[0] == '\\' && p[1] == 'u') p += 6;
                    v = '?';
                }
                if (out) {
                    if (v < 0x80) { if (o + 1 < n) out[o++] = (char)v; }
                    else if (v < 0x800) { if (o + 2 < n) { out[o++] = (char)(0xC0 | v >> 6); out[o++] = (char)(0x80 | (v & 0x3F)); } }
                    else if (o + 3 < n) { out[o++] = (char)(0xE0 | v >> 12); out[o++] = (char)(0x80 | ((v >> 6) & 0x3F)); out[o++] = (char)(0x80 | (v & 0x3F)); }
                }
                continue;
            }
            default: c = (unsigned char)e; break; // \" \\ \/
            }
        }
        if (out && o + 1 < n) out[o++] = (char)c;
    }
    if (*p != '"') return NULL;
    if (out && n) out[o] = 0;
    return p + 1;
}

// Skips any JSON value at p. Returns the pointer after it, or NULL.
static const char *json_skip(const char *p) {
    p = skip_ws(p);
    if (*p == '"') return json_str(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { p = json_str(p, NULL, 0); if (!p) return NULL; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
            p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++; // number / true / false / null
    return p;
}

typedef struct { char id[64], name[160], artist[160]; } jf_item;

// Walks the objects of the top-level "Items" array, calling cb for each with Id/Name/AlbumArtist filled in
// (Artists[0] if there is no AlbumArtist). Returns the number of objects, or -1 if there is no Items array.
static int json_items(const char *json, int (*cb)(const jf_item *, void *), void *ud) {
    const char *p = strstr(json, "\"Items\"");
    if (!p) return -1;
    p = skip_ws(p + 7);
    if (*p != ':') return -1;
    p = skip_ws(p + 1);
    if (*p != '[') return -1;
    p++;
    int count = 0;
    for (;;) {
        p = skip_ws(p);
        if (*p == ']' || !*p) break;
        if (*p == ',') { p++; continue; }
        if (*p != '{') { p = json_skip(p); if (!p) break; continue; }
        p++;
        jf_item it;
        memset(&it, 0, sizeof it);
        char first_artist[160] = "";
        for (;;) {
            p = skip_ws(p);
            if (*p == '}') { p++; break; }
            if (*p == ',') { p++; continue; }
            char key[32];
            p = json_str(p, key, sizeof key);
            if (!p) return count;
            p = skip_ws(p);
            if (*p != ':') return count;
            p = skip_ws(p + 1);
            const char *v = p;
            if (*v == '"' && !strcmp(key, "Id")) p = json_str(v, it.id, sizeof it.id);
            else if (*v == '"' && !strcmp(key, "Name")) p = json_str(v, it.name, sizeof it.name);
            else if (*v == '"' && !strcmp(key, "AlbumArtist")) p = json_str(v, it.artist, sizeof it.artist);
            else if (*v == '[' && !strcmp(key, "Artists")) {
                const char *a = skip_ws(v + 1);
                if (*a == '"') json_str(a, first_artist, sizeof first_artist);
                p = json_skip(v);
            } else p = json_skip(v);
            if (!p) return count;
        }
        if (!it.artist[0]) snprintf(it.artist, sizeof it.artist, "%s", first_artist);
        count++;
        if (it.id[0] && cb && cb(&it, ud)) break;
    }
    return count;
}

// ---- HTTP helpers ----

static void urlenc(const char *in, char *out, size_t n) {
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out[o++] = (char)c;
        else { out[o++] = '%'; out[o++] = hx[c >> 4]; out[o++] = hx[c & 15]; }
    }
    out[o] = 0;
}

static char *api_get(const char *fmt, ...) {
    char path[1024], url[1400];
    va_list a;
    va_start(a, fmt);
    vsnprintf(path, sizeof path, fmt, a);
    va_end(a);
    snprintf(url, sizeof url, "%s%s", g_base, path);
    int status = 0;
    char *body = vr_http_get(url, g_auth, &status, 8 << 20);
    if (!body || status != 200) {
        g_log("jellyfin: GET %s -> %d", path, status);
        free(body);
        return NULL;
    }
    return body;
}

static int first_id_cb(const jf_item *it, void *ud) { snprintf(ud, 64, "%s", it->id); return 1; }

struct user_find { const char *want; char id[64]; };
static int user_cb(const jf_item *it, void *ud) {
    struct user_find *u = ud;
    if (!u->id[0] || (u->want[0] && !strcasecmp(it->name, u->want))) snprintf(u->id, sizeof u->id, "%s", it->id);
    return u->want[0] && !strcasecmp(it->name, u->want);
}

struct add_ctx { char **tracks; int *nt; int max; int bitrate; int added; };
static int add_cb(const jf_item *it, void *ud) {
    struct add_ctx *c = ud;
    if (*c->nt >= c->max) return 1;
    char label[200];
    if (it->artist[0]) snprintf(label, sizeof label, "%s - %s", it->artist, it->name);
    else snprintf(label, sizeof label, "%s", it->name[0] ? it->name : it->id);
    for (char *q = label; *q; q++) if (*q == '=' || *q == '|' || *q == '\n' || *q == '\r') *q = '-'; // name=url, name|genre
    char line[1024];
    snprintf(line, sizeof line,
             "%s=%s/Audio/%s/stream.mp3?static=false&audioCodec=mp3&container=mp3&audioBitRate=%d"
             "&audioSampleRate=48000&maxAudioChannels=2&api_key=%s",
             label, g_base, it->id, c->bitrate * 1000, g_key);
    c->tracks[(*c->nt)++] = strdup(line);
    c->added++;
    return 0;
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = 0;
}

int jf_configured(void) {
    FILE *f = fopen(CFG, "r");
    if (!f) {
        if ((f = fopen(CFG, "w"))) {
            fprintf(f, "# GTA6-FM Jellyfin source. Fill in url + api_key to enable.\n"
                       "# url: plain http with the server's IP, e.g. http://192.168.1.10:8096\n"
                       "# api_key: Jellyfin Dashboard -> API Keys -> +\n"
                       "url=\n"
                       "api_key=\n"
                       "# optional: user name (default: first user), playlist name, or any item id (album/artist/library)\n"
                       "user=\n"
                       "playlist=\n"
                       "parent_id=\n"
                       "genre=\n"
                       "# limit: max tracks, 0 = all\n"
                       "limit=0\n"
                       "bitrate=192\n");
            fclose(f);
        }
        return 0;
    }
    char l[512]; int url = 0, key = 0;
    while (fgets(l, sizeof l, f)) {
        trim(l);
        if (!strncmp(l, "url=", 4)) url = l[4] != 0;
        else if (!strncmp(l, "api_key=", 8)) key = l[8] != 0;
    }
    fclose(f);
    return url && key;
}

int jf_load(void (*log)(const char *fmt, ...), char **tracks, int *nt, int max) {
    g_log = log;
    FILE *f = fopen(CFG, "r");
    if (!f) return 0;
    char user[128] = "", playlist[128] = "", parent[64] = "", genre[128] = "", l[512];
    int limit = 0, bitrate = 192; // 0 = whole library (up to the playlist size)
    g_base[0] = g_key[0] = 0;
    while (fgets(l, sizeof l, f)) {
        trim(l);
        if (l[0] == '#') continue;
        if (!strncmp(l, "url=", 4)) snprintf(g_base, sizeof g_base, "%s", l + 4);
        else if (!strncmp(l, "api_key=", 8)) snprintf(g_key, sizeof g_key, "%s", l + 8);
        else if (!strncmp(l, "user=", 5)) snprintf(user, sizeof user, "%s", l + 5);
        else if (!strncmp(l, "playlist=", 9)) snprintf(playlist, sizeof playlist, "%s", l + 9);
        else if (!strncmp(l, "parent_id=", 10)) snprintf(parent, sizeof parent, "%s", l + 10);
        else if (!strncmp(l, "genre=", 6)) snprintf(genre, sizeof genre, "%s", l + 6);
        else if (!strncmp(l, "limit=", 6)) limit = atoi(l + 6);
        else if (!strncmp(l, "bitrate=", 8)) bitrate = atoi(l + 8);
    }
    fclose(f);
    size_t bl = strlen(g_base);
    while (bl && g_base[bl - 1] == '/') g_base[--bl] = 0;
    if (!g_base[0] || !g_key[0]) { log("jellyfin: not configured (%s)", CFG); return 0; }
    if (strncmp(g_base, "http://", 7)) { log("jellyfin: url must be http:// (no TLS)"); return -1; }
    if (limit <= 0 || limit > max) limit = max;
    if (bitrate < 64 || bitrate > 320) bitrate = 192;
    snprintf(g_auth, sizeof g_auth,
             "Authorization: MediaBrowser Client=\"GTA6-FM\", Device=\"PS5\", DeviceId=\"gta6fm-ps5\", Version=\"2.0\", Token=\"%s\"\r\n"
             "X-Emby-Token: %s\r\n", g_key, g_key);

    // user id: playlists and user libraries are per user
    char uid[64] = "";
    char *body = api_get("/Users");
    if (body) {
        // /Users is a bare array: wrap the search so json_items finds it
        char *wrapped = malloc(strlen(body) + 16);
        if (wrapped) {
            sprintf(wrapped, "{\"Items\":%s}", body);
            struct user_find u = { user, "" };
            json_items(wrapped, user_cb, &u);
            snprintf(uid, sizeof uid, "%s", u.id);
            free(wrapped);
        }
        free(body);
    }
    if (!uid[0]) { log("jellyfin: could not read users from %s (url or api_key wrong?)", g_base); return -1; }
    log("jellyfin: server %s, user id %s", g_base, uid);

    if (!parent[0] && playlist[0]) {
        char q[256];
        urlenc(playlist, q, sizeof q);
        body = api_get("/Items?userId=%s&IncludeItemTypes=Playlist&Recursive=true&SearchTerm=%s&Limit=5", uid, q);
        if (body) { json_items(body, first_id_cb, parent); free(body); }
        if (!parent[0]) { log("jellyfin: playlist \"%s\" not found", playlist); return -1; }
        log("jellyfin: playlist \"%s\" = %s", playlist, parent);
    }

    char filt[512] = "";
    if (parent[0]) snprintf(filt, sizeof filt, "&ParentId=%s", parent);
    if (genre[0]) {
        char q[256];
        urlenc(genre, q, sizeof q);
        size_t fl = strlen(filt);
        snprintf(filt + fl, sizeof filt - fl, "&Genres=%s", q);
    }
    // playlists keep their own order; the library goes Artist/Album/track order (the player shuffles)
    const char *sort = parent[0] ? "" : "&SortBy=AlbumArtist,Album,ParentIndexNumber,IndexNumber,SortName";
    const char *q = "&IncludeItemTypes=Audio&Recursive=true&EnableImages=false&EnableUserData=false"
                    "&Fields=AlbumArtist";
    body = api_get("/Items?userId=%s%s%s%s&Limit=%d", uid, q, filt, sort, limit);
    if (!body) body = api_get("/Users/%s/Items?x=1%s%s%s&Limit=%d", uid, q, filt, sort, limit); // Jellyfin < 10.9
    if (!body) return -1;
    struct add_ctx c = { tracks, nt, max, bitrate, 0 };
    json_items(body, add_cb, &c);
    free(body);
    log("jellyfin: %d tracks loaded", c.added);
    return c.added;
}

// ---- cover art ----
// stream url ".../Audio/<id>/stream.mp3?...&api_key=<key>" -> base, id, key
static int split(const char *url, char *base, size_t bn, char *id, size_t in, char *key, size_t kn) {
    const char *a = strstr(url, "/Audio/"), *k = strstr(url, "api_key=");
    if (!a || !k) return -1;
    size_t n = (size_t)(a - url); if (n >= bn) return -1;
    memcpy(base, url, n); base[n] = 0;
    const char *s = a + 7, *e = strchr(s, '/'); if (!e || (size_t)(e - s) >= in) return -1;
    memcpy(id, s, (size_t)(e - s)); id[e - s] = 0;
    k += 8; e = strchr(k, '&'); n = e ? (size_t)(e - k) : strlen(k); if (n >= kn) return -1;
    memcpy(key, k, n); key[n] = 0;
    return 0;
}
static char *get_image(const char *base, const char *id, const char *key, int px, long *len) {
    char u[1400]; int st = 0;
    snprintf(u, sizeof u, "%s/Items/%s/Images/Primary?fillWidth=%d&fillHeight=%d&format=Jpg&quality=90&api_key=%s", base, id, px, px, key);
    char *b = vr_http_get_n(u, NULL, &st, 4 << 20, len);
    if (b && st == 200 && *len > 0) return b;
    free(b);
    return NULL;
}
int jf_is_track(const char *url) { return url && strstr(url, "/Audio/") && strstr(url, "api_key="); }
char *jf_image(const char *url, int px, long *len) {
    char base[512], id[64], key[128];
    *len = 0;
    const char *h = strstr(url, "http://");             // a playlist entry "Name=http://..." works too
    if (h) url = h;
    if (split(url, base, sizeof base, id, sizeof id, key, sizeof key)) return NULL;
    char *img = get_image(base, id, key, px, len);
    if (img) return img;
    char u[1400], hdr[256]; int st = 0;                        // no own picture: the album's
    snprintf(u, sizeof u, "%s/Items?ids=%s", base, id);
    snprintf(hdr, sizeof hdr, "Authorization: MediaBrowser Token=\"%s\"\r\n", key);   // /Items wants the token header
    char *j = vr_http_get(u, hdr, &st, 1 << 20);
    const char *p = j && st == 200 ? strstr(j, "\"AlbumId\":\"") : NULL;
    char alb[64] = "";
    if (p) { p += 11; const char *e = strchr(p, '"'); if (e && e - p < (long)sizeof alb) { memcpy(alb, p, (size_t)(e - p)); alb[e - p] = 0; } }
    free(j);
    return alb[0] ? get_image(base, alb, key, px, len) : NULL;
}
