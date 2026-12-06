// GTA6-FM: internet radio & local music player for GTA VI on jailbroken PS5.
// Integrates with the game's radio wheel as a "Custom" station.
//   music:    /data/gta6-fm/  and  /mnt/usb0..7/radio/
//   stations: /data/gta6-fm/stations.txt  (Name=http://host:port/path)
//   jellyfin: /data/gta6-fm/jellyfin.txt  (the "Jellyfin" folder)
//   settings: /data/gta6-fm/radio.txt     (shuffle=1, volume=35)
//   control:  UDP 0.0.0.0:9112 or /data/gta6-fm/cmd.txt:
//             next | prev | pause | resume | stop | vol N | diag | status
//   log:      /data/gta6-fm/radio.log
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "decoders.h"
#include "resample.h"
#include "stream.h"
#include "game.h"
#include "gpu_overlay.h"
#include "cover_art.h"
#include "jellyfin.h"
#include "passthru.h"
#include "wheel_art.h"
#include "radio_icon_png.h"
#include "../svc/svc_inject.h"

#define DIR_      "/data/gta6-fm"
#define LOCK_PORT 9118
#define MAXT      4096
#define CHUNK     2048
#define PKT       512
#define HIGH      (48000 * 8 / 10)

int sceKernelSendNotificationRequest(int, void *, size_t, int);

struct vr_hdr { char magic[4]; uint8_t type, flags; uint16_t reserved; uint32_t seq; };

static FILE *g_log;
static int g_sock = -1, g_logsock = -1;
#define SVCLOG_LINES 32
#define SVCLOG_LEN   200
static char g_svclog[SVCLOG_LINES][SVCLOG_LEN];
static int  g_svclog_idx;              /* next write slot (circular) */
static int  g_svclog_count;            /* total lines captured */
static struct sockaddr_in g_to;
static uint32_t g_seq;
static int g_out_radio = 1;     // output=radio: through the game's own radio stream (passthru.c) | speaker: ShellUI audio out
static int g_track_notify;      // track_notify=1: a notification per song (and shuffle change)
static int g_station = 1;       // station=vault: with output=radio, The Vault becomes the GTA6-FM station | tuned: any station
static int g_wheel_art;         // album art on the station's wheel icon (Jellyfin tracks)

static void L(const char *fmt, ...) {
    if (!g_log) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(g_log, "[%ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}
static void Ls(const char *s) {
    L("%s", s);
    snprintf(g_svclog[g_svclog_idx % SVCLOG_LINES], SVCLOG_LEN, "[inject] %s", s);
    g_svclog_idx = (g_svclog_idx + 1) % SVCLOG_LINES;
    g_svclog_count++;
}

static void notify(const char *fmt, ...) {
    char msg[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(msg, sizeof msg, fmt, a);
    va_end(a);
    struct __attribute__((packed)) {
        int32_t f[11];
        uint8_t use_icon;
        char message[1024];
        char icon[1024];
        char pad[1027];
    } req;
    _Static_assert(sizeof(req) == 0xc30, "");
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
    L("NOTE %s", msg);
}
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void pkt(uint8_t type, const void *data, int bytes) {
    if (g_out_radio) {
        if (type == 2) pt_push((const int16_t *)data, bytes / 4);
        else if (type == 6 || type == 7) pt_pause(type == 6);
        else if (type == 8) pt_flush();
        return;
    }
    static uint8_t b[sizeof(struct vr_hdr) + PKT * 4];
    struct vr_hdr h = {{'V', 'R', 'A', 'D'}, type, 0, 0, g_seq++};
    memcpy(b, &h, sizeof h);
    if (bytes) memcpy(b + sizeof h, data, bytes);
    sendto(g_sock, b, sizeof h + bytes, 0, (struct sockaddr *)&g_to, sizeof g_to);
}
static void pkt_begin(pid_t game_pid) {
    if (g_out_radio) return;
    static uint8_t b[sizeof(struct vr_hdr)];
    struct vr_hdr h = {{'V', 'R', 'A', 'D'}, 1, 0, 0, (uint32_t)game_pid};
    memcpy(b, &h, sizeof h);
    sendto(g_sock, b, sizeof h, 0, (struct sockaddr *)&g_to, sizeof g_to);
}
static void set_volume(int v) { uint32_t u = v < 0 ? 0 : v > 100 ? 100 : (uint32_t)v; pkt(5, &u, 4); }
static void write_nowplaying(const char *name) {
    FILE *f = fopen(DIR_ "/nowplaying.txt", "w");
    if (f) { fprintf(f, "%.30s", name); fclose(f); }
    if (game_has_bridge()) return;
    char buf[64];
    memset(buf, 0, sizeof buf);
    snprintf(buf, sizeof buf, "%.63s", name);
    pkt(10, buf, 64);
}

static long ping(void) {
    if (g_out_radio) return pt_buffered();
    pkt(4, NULL, 0);
    char r[64];
    ssize_t n = recv(g_sock, r, sizeof r - 1, 0);
    if (n <= 4 || memcmp(r, "PONG", 4)) return -1;
    r[n] = 0;
    return strtol(r + 5, NULL, 10);
}
static void drain_service_log(void) {
    char b[600];
    ssize_t n;
    while (g_logsock >= 0 && (n = recv(g_logsock, b, sizeof b - 1, MSG_DONTWAIT)) > 0) {
        b[n] = 0;
        if (n && b[n - 1] == '\n') b[n - 1] = 0;
        L("%s", b);
        snprintf(g_svclog[g_svclog_idx % SVCLOG_LINES], SVCLOG_LEN, "%s", b);
        g_svclog_idx = (g_svclog_idx + 1) % SVCLOG_LINES;
        g_svclog_count++;
    }
}

// ---------------- settings + playlist ----------------
static int g_shuffle = 1, g_volume = 35;
static double g_target = -12;                    /* loudness=: LUFS every song is levelled to (0 = off) */
static int g_user_pause;
static int g_use_tags = 1;                        /* tags=0: song names from file names only */
static int g_widget;
static void load_settings(void) {
    FILE *f = fopen(DIR_ "/radio.txt", "r");
    if (!f) {
        if ((f = fopen(DIR_ "/radio.txt", "w"))) {
            fprintf(f, "# GTA6-FM settings.\n"
                       "# Put music (mp3/flac/wav/ogg) in /data/gta6-fm/ or USB:/radio/\n"
                       "# Add stations in /data/gta6-fm/stations.txt\n"
                       "shuffle=1\n"
                       "volume=35\n"
                       "# loudness=-12: normalize all songs to -12 LUFS (0 = off)\n"
                       "loudness=-12\n"
                       "# tags=1: read song tags (Artist - Title); 0: file names only\n"
                       "tags=1\n"
                       "# output=radio: through the game's own radio (muffling, car speakers); speaker: separate ShellUI output\n"
                       "output=radio\n"
                       "# track_notify=1: a notification for every song (output=radio) and shuffle change\n"
                       "track_notify=0\n"
                       "# with output=radio: station=vault: GTA6-FM is its own station on the wheel (The Vault's slot); tuned: plays over any station\n"
                       "station=vault\n"
                       "# autostart=0: wait for Custom station in wheel; 1: play right away\n"
                       "autostart=0\n");
            fclose(f);
        }
        return;
    }
    char l[128];
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "shuffle=", 8)) g_shuffle = atoi(l + 8) != 0;
        else if (!strncmp(l, "volume=", 7)) g_volume = atoi(l + 7);
        else if (!strncmp(l, "mode=", 5)) (void)0;
        else if (!strncmp(l, "loudness=", 9)) g_target = atof(l + 9);
        else if (!strncmp(l, "tags=", 5)) g_use_tags = atoi(l + 5) != 0;
        else if (!strncmp(l, "widget=", 7)) g_widget = atoi(l + 7) != 0;
        else if (!strncmp(l, "output=", 7)) g_out_radio = strncmp(l + 7, "speaker", 7) != 0;
        else if (!strncmp(l, "track_notify=", 13)) g_track_notify = atoi(l + 13) != 0;
        else if (!strncmp(l, "station=", 8)) g_station = strncmp(l + 8, "tuned", 5) != 0;
        else if (!strncmp(l, "autostart=", 10)) (void)0;
    }
    fclose(f);
}
static void load_buttons(void) {
    FILE *f = fopen(DIR_ "/buttons.txt", "r");
    if (!f) {
        if ((f = fopen(DIR_ "/buttons.txt", "w"))) {
            fprintf(f, "# GTA6-FM button mapping.\n"
                       "# Format: action=BUTTON+BUTTON\n"
                       "# Buttons: UP DOWN LEFT RIGHT L1 R1 TRIANGLE CIRCLE CROSS SQUARE\n"
                       "menu_toggle=R1+DOWN\n"
                       "pause=R1+CIRCLE\n"
                       "next=R1+RIGHT\n"
                       "prev=R1+LEFT\n");
            fclose(f);
        }
        return;
    }
    char l[128];
    while (fgets(l, sizeof l, f)) {
        size_t len = strlen(l);
        while (len && (l[len - 1] == '\n' || l[len - 1] == '\r')) l[--len] = 0;
        if (!len || l[0] == '#') continue;
        char *eq = strchr(l, '=');
        if (!eq) continue;
        *eq = 0;
        game_set_button(l, eq + 1);
    }
    fclose(f);
    L("buttons: loaded from buttons.txt");
}
static void save_settings(void) {
    FILE *f = fopen(DIR_ "/radio.txt", "w");
    if (!f) return;
    fprintf(f, "# GTA6-FM settings.\n"
               "shuffle=%d\n"
               "volume=%d\n"
               "loudness=%g\n"
               "tags=%d\n"
               "widget=%d\n"
               "output=%s\n"
               "track_notify=%d\n"
               "station=%s\n",
           g_shuffle, g_volume, g_target, g_use_tags, g_widget, g_out_radio ? "radio" : "speaker", g_track_notify,
           g_station ? "vault" : "tuned");
    fclose(f);
}
#define FAV_FILE DIR_ "/favorites.txt"
#define MAX_FAV 512
static char *g_favs[MAX_FAV];
static int g_nfav;

static void fav_load(void) {
    for (int i = 0; i < g_nfav; i++) free(g_favs[i]);
    g_nfav = 0;
    FILE *f = fopen(FAV_FILE, "r");
    if (!f) return;
    char l[512];
    while (fgets(l, sizeof l, f) && g_nfav < MAX_FAV) {
        size_t n = strlen(l);
        while (n && (l[n-1] == '\n' || l[n-1] == '\r')) l[--n] = 0;
        if (n) g_favs[g_nfav++] = strdup(l);
    }
    fclose(f);
}

static void fav_save(void) {
    FILE *f = fopen(FAV_FILE, "w");
    if (!f) return;
    for (int i = 0; i < g_nfav; i++)
        fprintf(f, "%s\n", g_favs[i]);
    fclose(f);
}

static int fav_contains(const char *path) {
    for (int i = 0; i < g_nfav; i++)
        if (strcmp(g_favs[i], path) == 0) return 1;
    return 0;
}

static void fav_toggle(const char *path) {
    for (int i = 0; i < g_nfav; i++) {
        if (strcmp(g_favs[i], path) == 0) {
            free(g_favs[i]);
            g_favs[i] = g_favs[--g_nfav];
            g_favs[g_nfav] = NULL;
            fav_save();
            return;
        }
    }
    if (g_nfav < MAX_FAV) {
        g_favs[g_nfav++] = strdup(path);
        fav_save();
    }
}

static char *g_tracks[MAXT];
static int g_nt;
static int ext_m3u(const char *p) {
    size_t n = strlen(p);
    return n > 4 && (!strcasecmp(p + n - 4, ".m3u") || !strcasecmp(p + n - 5, ".m3u8"));
}
static void load_m3u(const char *path, const char *dir) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char extinf[256] = {0};
    char l[512];
    while (fgets(l, sizeof l, f) && g_nt < MAXT) {
        size_t len = strlen(l);
        while (len && (l[len - 1] == '\n' || l[len - 1] == '\r')) l[--len] = 0;
        if (!len) continue;
        if (!strncmp(l, "#EXTINF:", 8)) {
            char *comma = strchr(l + 8, ',');
            if (comma) { strncpy(extinf, comma + 1, 255); extinf[255] = 0; }
            continue;
        }
        if (l[0] == '#') continue;
        if (!strncmp(l, "http://", 7) || !strncmp(l, "https://", 8)) {
            if (extinf[0]) {
                char entry[768];
                snprintf(entry, sizeof entry, "%s=%s", extinf, l);
                g_tracks[g_nt++] = strdup(entry);
            } else {
                g_tracks[g_nt++] = strdup(l);
            }
        } else {
            char p[512];
            if (l[0] == '/')
                snprintf(p, sizeof p, "%s", l);
            else
                snprintf(p, sizeof p, "%s/%s", dir, l);
            if (vr_is_audio(p))
                g_tracks[g_nt++] = strdup(p);
        }
        extinf[0] = 0;
    }
    fclose(f);
}
static void load_m3u_all(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_nt < MAXT) {
        if (e->d_name[0] == '.' || !ext_m3u(e->d_name)) continue;
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        load_m3u(p, dir);
    }
    closedir(d);
}
static void scan(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_nt < MAXT) {
        if (e->d_name[0] == '.' || !vr_is_audio(e->d_name)) continue;
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        g_tracks[g_nt++] = strdup(p);
    }
    closedir(d);
}
static void load_stations(void) {
    FILE *f = fopen(DIR_ "/stations.txt", "r");
    if (!f) {
        if ((f = fopen(DIR_ "/stations.txt", "w"))) {
            fprintf(f, "# GTA6-FM internet radio stations.\n"
                       "# One per line: Station Name=http://host:port/path\n"
                       "# Lines starting with # are ignored.\n"
                       "# HTTP only - HTTPS will not work.\n#\n"
                       "# Optional genre tag: Name|Genre=http://url\n"
                       "THE LYNX CLASSIC ROCK|Rock=http://rock-lynxradio.radioca.st/stream\n"
                       "90s90s Hits|Pop=http://streams.90s90s.de/pop/mp3-192/streams.90s90s.de/\n"
                       "101 SMOOTH JAZZ|Jazz=http://jking.cdnstream1.com/b22139_128mp3\n"
                       "Bassdrive DnB|DnB=http://bassdrive.radioca.st:8702/\n"
                       "Radio 105|Pop=http://icecast.unitedradio.it/Radio105.mp3\n"
                       "Nightwave Plaza|Synth=http://radio.plaza.one/mp3\n"
                       "Hard Rock Heaven|Rock=http://hydra.cdnstream.com/1521_128\n"
                       "Your Classical Relax|Classical=http://relax.stream.publicradio.org/relax.mp3\n");
            fclose(f);
        }
        return;
    }
    char l[512];
    while (fgets(l, sizeof l, f) && g_nt < MAXT) {
        size_t len = strlen(l);
        while (len && (l[len - 1] == '\n' || l[len - 1] == '\r')) l[--len] = 0;
        if (!len || l[0] == '#') continue;
        char *url = strstr(l, "http://");
        if (!url) url = strstr(l, "https://");
        if (!url) continue;
        char *eq = strchr(l, '=');
        if (eq && eq < url) {
            g_tracks[g_nt++] = strdup(l);
        } else {
            g_tracks[g_nt++] = strdup(url);
        }
    }
    fclose(f);
}
static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static const char *url_of(const char *track) {
    const char *url = strstr(track, "http://");
    if (!url) url = strstr(track, "https://");
    if (!url) return track;
    char *eq = strchr(track, '=');
    if (eq && eq < url) return eq + 1;
    return url;
}

// ---------------- song tags (ID3v2, ID3v1, FLAC Vorbis comments) ----------------
static void tg_put(char *o, size_t n, size_t *k, uint32_t c) {
    if (c < 0x20 || c == 0x7F) c = ' ';
    char t[4]; int m;
    if (c < 0x80) { t[0] = (char)c; m = 1; }
    else if (c < 0x800) { t[0] = (char)(0xC0 | c >> 6); t[1] = (char)(0x80 | (c & 63)); m = 2; }
    else if (c < 0x10000) { t[0] = (char)(0xE0 | c >> 12); t[1] = (char)(0x80 | (c >> 6 & 63)); t[2] = (char)(0x80 | (c & 63)); m = 3; }
    else { t[0] = (char)(0xF0 | c >> 18); t[1] = (char)(0x80 | (c >> 12 & 63)); t[2] = (char)(0x80 | (c >> 6 & 63)); t[3] = (char)(0x80 | (c & 63)); m = 4; }
    if (*k + (size_t)m >= n) return;
    memcpy(o + *k, t, (size_t)m); *k += (size_t)m;
}
static void tg_trim(char *o) {
    size_t l = strlen(o);
    while (l && o[l - 1] == ' ') o[--l] = 0;
    size_t s = 0; while (o[s] == ' ') s++;
    if (s) memmove(o, o + s, strlen(o + s) + 1);
}
static void tg_text(const uint8_t *p, size_t len, char *o, size_t n) {
    size_t k = 0; o[0] = 0;
    if (!len || n < 2) return;
    uint8_t enc = p[0]; p++; len--;
    if (enc == 1 || enc == 2) {
        int be = enc == 2;
        if (len >= 2 && p[0] == 0xFF && p[1] == 0xFE) { be = 0; p += 2; len -= 2; }
        else if (len >= 2 && p[0] == 0xFE && p[1] == 0xFF) { be = 1; p += 2; len -= 2; }
        for (size_t i = 0; i + 1 < len; i += 2) {
            uint32_t c = be ? (uint32_t)(p[i] << 8 | p[i + 1]) : (uint32_t)(p[i + 1] << 8 | p[i]);
            if (!c) break;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) {
                uint32_t d = be ? (uint32_t)(p[i + 2] << 8 | p[i + 3]) : (uint32_t)(p[i + 3] << 8 | p[i + 2]);
                if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
            }
            tg_put(o, n, &k, c);
        }
    } else if (enc == 3) {
        for (size_t i = 0; i < len && p[i] && k + 1 < n; i++) o[k++] = p[i] < 0x20 ? ' ' : (char)p[i];
    } else {
        for (size_t i = 0; i < len && p[i]; i++) tg_put(o, n, &k, p[i]);
    }
    o[k] = 0; tg_trim(o);
}
static uint32_t tg_ss(const uint8_t *b) { return (uint32_t)(b[0] & 0x7F) << 21 | (uint32_t)(b[1] & 0x7F) << 14 | (uint32_t)(b[2] & 0x7F) << 7 | (b[3] & 0x7F); }
static void tg_id3(FILE *f, char *ti, char *ar, size_t n) {
    uint8_t h[10];
    if (fread(h, 1, 10, f) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        uint32_t sz = tg_ss(h + 6);
        if (sz > 4u << 20) sz = 4u << 20;
        uint8_t *t = malloc(sz ? sz : 1);
        if (t && fread(t, 1, sz, f) == sz) {
            int v = h[3]; size_t at = 0;
            if ((h[5] & 0x80) && v < 4) {
                size_t w = 0;
                for (size_t i = 0; i < sz; i++) { t[w++] = t[i]; if (t[i] == 0xFF && i + 1 < sz && !t[i + 1]) i++; }
                sz = (uint32_t)w;
            }
            if ((h[5] & 0x40) && v >= 3 && sz >= 4)
                at = v == 4 ? tg_ss(t) : 4 + ((uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 | (uint32_t)t[2] << 8 | t[3]);
            size_t hl = v == 2 ? 6 : 10;
            while (at + hl <= sz && t[at]) {
                const uint8_t *fr = t + at; uint32_t fl;
                if (v == 2) fl = (uint32_t)fr[3] << 16 | (uint32_t)fr[4] << 8 | fr[5];
                else if (v == 4) fl = tg_ss(fr + 4);
                else fl = (uint32_t)fr[4] << 24 | (uint32_t)fr[5] << 16 | (uint32_t)fr[6] << 8 | fr[7];
                if (fl > sz - at - hl) break;
                int skip = v >= 3 && (v == 4 ? (fr[9] & 0x0E) : (fr[9] & 0xC0));
                if (!skip) {
                    if (!memcmp(fr, v == 2 ? "TT2" : "TIT2", v == 2 ? 3 : 4)) tg_text(fr + hl, fl, ti, n);
                    else if (!memcmp(fr, v == 2 ? "TP1" : "TPE1", v == 2 ? 3 : 4)) tg_text(fr + hl, fl, ar, n);
                }
                at += hl + fl;
            }
        }
        free(t);
    }
    if (ti[0]) return;
    uint8_t v1[128];
    if (!fseek(f, -128, SEEK_END) && fread(v1, 1, 128, f) == 128 && !memcmp(v1, "TAG", 3)) {
        size_t k = 0;
        for (int i = 3; i < 33 && v1[i]; i++) tg_put(ti, n, &k, v1[i]);
        ti[k] = 0; tg_trim(ti);
        if (!ar[0]) { k = 0; for (int i = 33; i < 63 && v1[i]; i++) tg_put(ar, n, &k, v1[i]); ar[k] = 0; tg_trim(ar); }
    }
}
static int tg_key(const uint8_t *b, const char *k) {
    for (; *k; b++, k++) { uint8_t c = *b; if (c >= 'a' && c <= 'z') c -= 32; if (c != (uint8_t)*k) return 0; }
    return 1;
}
static uint32_t tg_le(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static void tg_flac(FILE *f, char *ti, char *ar, size_t n) {
    uint8_t h[4];
    if (fread(h, 1, 4, f) != 4 || memcmp(h, "fLaC", 4)) return;
    for (int blocks = 0; blocks < 64 && fread(h, 1, 4, f) == 4; blocks++) {
        uint32_t len = (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
        if ((h[0] & 0x7F) == 4) {
            uint8_t *b = len < (1u << 20) ? malloc(len ? len : 1) : NULL;
            if (b && fread(b, 1, len, f) == len && len >= 8) {
                uint64_t at = 4 + (uint64_t)tg_le(b);
                if (at + 4 <= len) {
                    uint32_t cnt = tg_le(b + at); at += 4;
                    for (uint32_t i = 0; i < cnt && at + 4 <= len; i++) {
                        uint32_t cl = tg_le(b + at); at += 4;
                        if (cl > len - at) break;
                        char *dst = NULL; uint32_t kl = 0;
                        if (cl > 6 && tg_key(b + at, "TITLE=")) { dst = ti; kl = 6; }
                        else if (cl > 7 && tg_key(b + at, "ARTIST=")) { dst = ar; kl = 7; }
                        if (dst && !dst[0]) {
                            size_t m = cl - kl < n - 1 ? cl - kl : n - 1;
                            memcpy(dst, b + at + kl, m); dst[m] = 0;
                            for (size_t j = 0; j < m; j++) if ((uint8_t)dst[j] < 0x20) dst[j] = ' ';
                            tg_trim(dst);
                        }
                        at += cl;
                    }
                }
            }
            free(b);
            return;
        }
        if (h[0] & 0x80) return;
        if (fseek(f, (long)len, SEEK_CUR)) return;
    }
}
static double tg_replaygain(const char *path) {
    if (!path) return 0;
    const char *url = strstr(path, "http://");
    if (url) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    double rg = 0;
    const char *ext = strrchr(path, '.');
    if (ext && !strcasecmp(ext, ".mp3")) {
        uint8_t h[10];
        if (fread(h, 1, 10, f) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 3 && h[3] <= 4) {
            uint32_t sz = tg_ss(h + 6);
            if (sz > 4u << 20) sz = 4u << 20;
            uint8_t *t = malloc(sz ? sz : 1);
            if (t && fread(t, 1, sz, f) == sz) {
                int v = h[3]; size_t at = 0;
                if ((h[5] & 0x40) && v >= 3 && sz >= 4)
                    at = v == 4 ? tg_ss(t) : 4 + ((uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 | (uint32_t)t[2] << 8 | t[3]);
                size_t hl = 10;
                while (at + hl <= sz && t[at]) {
                    const uint8_t *fr = t + at; uint32_t fl;
                    if (v == 4) fl = tg_ss(fr + 4);
                    else fl = (uint32_t)fr[4] << 24 | (uint32_t)fr[5] << 16 | (uint32_t)fr[6] << 8 | fr[7];
                    if (fl > sz - at - hl) break;
                    if (!memcmp(fr, "TXXX", 4) && fl > 1) {
                        char desc[64]; desc[0] = 0;
                        tg_text(fr + hl, fl, desc, sizeof desc);
                        if (strcasestr(desc, "replaygain_track_gain")) {
                            const uint8_t *p2 = fr + hl + 1;
                            size_t rem = fl - 1;
                            uint8_t enc = fr[hl];
                            size_t skip = strlen(desc) + 1;
                            if (enc == 0 && rem > skip) rg = atof((const char *)p2 + skip);
                            else if (enc == 3 && rem > skip) rg = atof((const char *)p2 + skip);
                        }
                    }
                    at += hl + fl;
                }
            }
            free(t);
        }
    } else if (ext && !strcasecmp(ext, ".flac")) {
        uint8_t h[4];
        if (fread(h, 1, 4, f) == 4 && !memcmp(h, "fLaC", 4)) {
            for (int blocks = 0; blocks < 64 && fread(h, 1, 4, f) == 4; blocks++) {
                uint32_t len = (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
                if ((h[0] & 0x7F) == 4) {
                    uint8_t *b = len < (1u << 20) ? malloc(len ? len : 1) : NULL;
                    if (b && fread(b, 1, len, f) == len && len >= 8) {
                        uint64_t at2 = 4 + (uint64_t)tg_le(b);
                        if (at2 + 4 <= len) {
                            uint32_t cnt = tg_le(b + at2); at2 += 4;
                            for (uint32_t i = 0; i < cnt && at2 + 4 <= len; i++) {
                                uint32_t cl = tg_le(b + at2); at2 += 4;
                                if (cl > len - at2) break;
                                if (cl > 26 && tg_key(b + at2, "REPLAYGAIN_TRACK_GAIN=")) {
                                    char val[32]; size_t vl = cl - 22;
                                    if (vl > 31) vl = 31;
                                    memcpy(val, b + at2 + 22, vl); val[vl] = 0;
                                    rg = atof(val);
                                }
                                at2 += cl;
                            }
                        }
                    }
                    free(b);
                    break;
                }
                if (h[0] & 0x80) break;
                if (fseek(f, (long)len, SEEK_CUR)) break;
            }
        }
    }
    fclose(f);
    if (rg != 0) rg = -18.0 + rg;
    return rg;
}
static char g_song_ti[160], g_song_ar[160];
static int g_thumb_start = -1;

static const char *title_of(const char *p, char *out, size_t n) {
    const char *url = strstr(p, "http://");
    if (!url) url = strstr(p, "https://");
    char *eq = strchr(p, '=');
    if (eq && url && eq < url) {
        char raw[256];
        size_t nlen = (size_t)(eq - p);
        if (nlen >= sizeof raw) nlen = sizeof raw - 1;
        memcpy(raw, p, nlen);
        raw[nlen] = 0;
        char *pipe = strchr(raw, '|');
        if (pipe) {
            *pipe = 0;
            snprintf(out, n, "[%s] %s", pipe + 1, raw);
        } else {
            snprintf(out, n, "%s", raw);
        }
        g_song_ti[0] = g_song_ar[0] = 0;
        return out;
    }
    g_song_ti[0] = g_song_ar[0] = 0;
    if (g_use_tags && !url) {
        char ti[160] = "", ar[160] = "";
        FILE *f = fopen(p, "rb");
        if (f) {
            const char *e = strrchr(p, '.');
            if (e && !strcasecmp(e, ".flac")) tg_flac(f, ti, ar, sizeof ti);
            else if (e && !strcasecmp(e, ".mp3")) tg_id3(f, ti, ar, sizeof ti);
            fclose(f);
        }
        if (ti[0]) {
            snprintf(g_song_ti, sizeof g_song_ti, "%s", ti);
            snprintf(g_song_ar, sizeof g_song_ar, "%s", ar);
            if (ar[0]) snprintf(out, n, "%s - %s", ar, ti);
            else snprintf(out, n, "%s", ti);
            return out;
        }
    }
    const char *b = strrchr(p, '/');
    snprintf(out, n, "%s", b ? b + 1 : p);
    char *dot = strrchr(out, '.');
    if (dot) *dot = 0;
    snprintf(g_song_ti, sizeof g_song_ti, "%s", out);
    return out;
}

// ---------------- categories ----------------
#define MAX_CATS 12
struct category { char name[32]; int type; char path[256]; };
static struct category g_cats[MAX_CATS];
static int g_ncat;
static int g_cur_cat;
static char *g_canon[MAXT];     // the folder's own order (sorted / Jellyfin's), what shuffle off goes back to
static void shuffle_tracks(void) {
    for (int i = g_nt - 1; i > 0; i--) { int j = rand() % (i + 1); char *x = g_tracks[i]; g_tracks[i] = g_tracks[j]; g_tracks[j] = x; }
}

static void scan_categories(void) {
    g_ncat = 0;
    fav_load();
    snprintf(g_cats[g_ncat].name, 32, "All");
    g_cats[g_ncat].type = 0;
    g_ncat++;
    if (g_ncat < MAX_CATS) {
        snprintf(g_cats[g_ncat].name, 32, "Favorites");
        g_cats[g_ncat].type = 5;
        g_ncat++;
    }
    { struct stat sb;
      if (stat(DIR_ "/stations.txt", &sb) == 0) {
        snprintf(g_cats[g_ncat].name, 32, "Radio");
        g_cats[g_ncat].type = 1;
        g_ncat++;
    } }
    if (g_ncat < MAX_CATS && jf_configured()) {
        snprintf(g_cats[g_ncat].name, 32, "Jellyfin");
        g_cats[g_ncat].type = 6;
        g_ncat++;
    }
    { DIR *md = opendir(DIR_);
      if (md) { struct dirent *me; int found = 0;
        while ((me = readdir(md))) { if (ext_m3u(me->d_name)) { found = 1; break; } }
        closedir(md);
        if (found && g_ncat < MAX_CATS) {
            snprintf(g_cats[g_ncat].name, 32, "Playlists");
            g_cats[g_ncat].type = 4;
            g_ncat++;
        }
    } }
    { DIR *d = opendir(DIR_);
      if (d) { struct dirent *e;
        while ((e = readdir(d)) && g_ncat < MAX_CATS) {
            if (e->d_name[0] == '.') continue;
            if (strcasecmp(e->d_name, "themes") == 0) continue;
            if (strcasecmp(e->d_name, "icons") == 0) continue;
            if (strcasecmp(e->d_name, "covers") == 0) continue;
            char p[512]; snprintf(p, sizeof p, "%s/%s", DIR_, e->d_name);
            struct stat sb; if (stat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) {
                snprintf(g_cats[g_ncat].name, 32, "%s", e->d_name);
                g_cats[g_ncat].type = 3;
                snprintf(g_cats[g_ncat].path, 256, "%s", p);
                g_ncat++;
            }
        }
        closedir(d);
    } }
    for (int u = 0; u < 8 && g_ncat < MAX_CATS; u++) {
        char p[64]; snprintf(p, sizeof p, "/mnt/usb%d/radio", u);
        struct stat sb;
        if (stat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) {
            snprintf(g_cats[g_ncat].name, 32, "USB%d", u);
            g_cats[g_ncat].type = 2;
            snprintf(g_cats[g_ncat].path, 256, "%s", p);
            g_ncat++;
        }
    }
}
static void reload_playlist(int cat) {
    static char *jf[MAXT]; int njf = 0;
    if (g_cats[cat].type == 6 && jf_load(L, jf, &njf, MAXT) <= 0) {   // fetch first: a failed fetch keeps the list
        for (int k = 0; k < njf; k++) free(jf[k]);
        notify("Jellyfin failed - see radio.log");
        return;
    }
    for (int i = 0; i < g_nt; i++) { free(g_tracks[i]); g_tracks[i] = NULL; }
    g_nt = 0;
    g_thumb_start = -1;
    switch (g_cats[cat].type) {
    case 0:
        scan(DIR_);
        for (int c = 0; c < g_ncat; c++)
            if (g_cats[c].type == 3) scan(g_cats[c].path);
        for (int u = 0; u < 8; u++) { char p[32]; snprintf(p, sizeof p, "/mnt/usb%d/radio", u); scan(p); }
        load_stations();
        load_m3u_all(DIR_);
        break;
    case 1: load_stations(); break;
    case 2: case 3: scan(g_cats[cat].path); break;
    case 4: load_m3u_all(DIR_); break;
    case 5:
        for (int i = 0; i < g_nfav && g_nt < MAXT; i++) {
            struct stat sb;
            if (stat(g_favs[i], &sb) == 0 || strchr(g_favs[i], '='))
                g_tracks[g_nt++] = strdup(g_favs[i]);
        }
        break;
    case 6: memcpy(g_tracks, jf, njf * sizeof jf[0]); g_nt = njf; break;
    }
    if (!g_nt) return;
    if (g_cats[cat].type != 6) qsort(g_tracks, g_nt, sizeof g_tracks[0], cmp);   // Jellyfin: album / playlist order
    memcpy(g_canon, g_tracks, g_nt * sizeof g_tracks[0]);
    if (g_shuffle) {
        srand((unsigned)time(NULL));
        shuffle_tracks();
    }
    g_cur_cat = cat;
}

static char g_title[256];

// ---------------- menu (MVFG-style) ----------------
enum { MI_MODE, MI_CATEGORY, MI_ORDER, MI_THEME, MI_BROWSE, MI_REFRESH, MI_COUNT };
static int g_menu_open;
static int g_menu_sel;
static int g_pending_cat;
static int g_fm_mode;    /* 0=offline, 1=FM(radio streams) */
static char g_menu_text[512];
static int g_menu_dirty = 1;

static int g_cur;
static int g_browse_open;
static int g_browse_sel;
static int g_browse_play = -1;  /* track index to jump to, -1 = none */
static int g_browse_used;       /* set when browse-play fired, skip cat reload on close */
static void browse_push(void);
static int g_tab;               /* 0=folders, 1=tracks, 2=settings */
static int g_folder_sel;
static int g_settings_sel;

// wheel L3 / Settings "Order" / "shuffle" command: reshuffle, or back to the folder's order; the song keeps playing
static void toggle_shuffle(void) {
    if (!g_nt) return;
    char *cur = g_tracks[g_cur];
    g_shuffle = !g_shuffle;
    if (g_shuffle) shuffle_tracks();
    else memcpy(g_tracks, g_canon, g_nt * sizeof g_tracks[0]);
    for (int k = 0; k < g_nt; k++) if (g_tracks[k] == cur) { g_cur = k; break; }
    g_thumb_start = -1;
    save_settings();
    L("shuffle %s (track %d of %d)", g_shuffle ? "on, reshuffled" : "off, folder order", g_cur + 1, g_nt);
    if (g_track_notify) notify(g_shuffle ? "Shuffle on" : "Shuffle off");
}
static int find_cat(int type) {
    for (int i = 0; i < g_ncat; i++)
        if (g_cats[i].type == type) return i;
    return -1;
}
static int find_radio_cat(void) { return find_cat(1); }

static void save_resume(void) {
    FILE *f = fopen(DIR_ "/resume.txt", "w");
    if (!f) return;
    fprintf(f, "%s\n%s\n", g_cats[g_cur_cat].name, g_tracks[g_cur]);
    fclose(f);
}
static int load_resume(void) {
    FILE *f = fopen(DIR_ "/resume.txt", "r");
    if (!f) return 0;
    char cat[32] = {0}, track[512] = {0};
    if (!fgets(cat, sizeof cat, f)) { fclose(f); return 0; }
    if (!fgets(track, sizeof track, f)) { fclose(f); return 0; }
    fclose(f);
    size_t cl = strlen(cat); while (cl && (cat[cl-1]=='\n'||cat[cl-1]=='\r')) cat[--cl]=0;
    size_t tl = strlen(track); while (tl && (track[tl-1]=='\n'||track[tl-1]=='\r')) track[--tl]=0;
    if (!cl || !tl) return 0;
    int ci = -1;
    for (int c = 0; c < g_ncat; c++)
        if (strcmp(g_cats[c].name, cat) == 0) { ci = c; break; }
    if (ci < 0) return 0;
    reload_playlist(ci);
    for (int t = 0; t < g_nt; t++)
        if (strcmp(g_tracks[t], track) == 0) {
            L("resume: cat='%s' track=%d '%s'", cat, t, track);
            g_cur_cat = ci;
            return t + 1;
        }
    L("resume: cat='%s' found but track not found", cat);
    g_cur_cat = ci;
    return 0;
}

static void build_folders(void) {
    struct ov_folder folders[OV_MAX_FOLDERS];
    int count = 0;
    for (int i = 0; i < g_ncat && count < OV_MAX_FOLDERS; i++) {
        struct ov_folder *f = &folders[count];
        snprintf(f->name, 32, "%s", g_cats[i].name);
        f->count = (i == g_cur_cat) ? g_nt : 0;
        f->enabled = 1;
        switch (g_cats[i].type) {
        case 0: f->icon = 0; snprintf(f->detail, 48, "All music"); break;
        case 1: f->icon = 5; f->detail[0] = 0; break;
        case 2: f->icon = 3; snprintf(f->detail, 48, "USB drive"); break;
        case 3: f->icon = 1; f->detail[0] = 0; break;
        case 4: f->icon = 4; snprintf(f->detail, 48, "M3U playlists"); break;
        case 5: f->icon = 4; snprintf(f->detail, 48, "%d saved", g_nfav); break;
        case 6: f->icon = 2; snprintf(f->detail, 48, "Jellyfin server"); break;
        default: f->icon = 1; f->detail[0] = 0; break;
        }
        if (i == g_cur_cat)
            snprintf(f->detail, 48, "Now playing  %d tracks", g_nt);
        count++;
    }
    if (g_folder_sel >= count) g_folder_sel = count - 1;
    if (g_folder_sel < 0) g_folder_sel = 0;
    ov_set_folders(folders, count, g_folder_sel);
}

static void settings_build(void) {
    struct ov_menu_item items[8];
    int count = 0;
    snprintf(items[count].label, 32, "Order");
    snprintf(items[count].value, 48, "%s", g_shuffle ? "Shuffle" : "In Order");
    count++;
    snprintf(items[count].label, 32, "Theme");
    snprintf(items[count].value, 48, "%s", ov_theme_name(ov_get_theme()));
    count++;
    snprintf(items[count].label, 32, "Widget");
    snprintf(items[count].value, 48, "%s", g_widget ? "On" : "Off");
    count++;
    snprintf(items[count].label, 32, "Refresh");
    snprintf(items[count].value, 48, "Rescan library");
    count++;
    snprintf(items[count].label, 32, "Covers");
    snprintf(items[count].value, 48, "Rescan covers");
    count++;
    snprintf(items[count].label, 32, "About");
    snprintf(items[count].value, 48, "GTA6-FM v3.0");
    count++;
    if (g_settings_sel >= count) g_settings_sel = count - 1;
    ov_set_menu_data(items, count, g_settings_sel);
}

static void push_tab_data(void) {
    if (g_tab == OV_TAB_FOLDERS) build_folders();
    else if (g_tab == OV_TAB_TRACKS) browse_push();
    else if (g_tab == OV_TAB_SETTINGS) settings_build();
}

static int folders_event(int ev) {
    switch (ev) {
    case GMENU_UP:
        if (g_folder_sel > 0) { g_folder_sel--; build_folders(); }
        break;
    case GMENU_DOWN:
        if (g_folder_sel < g_ncat - 1) { g_folder_sel++; build_folders(); }
        break;
    case GMENU_CROSS: {
        int cat = g_folder_sel;
        if (cat >= 0 && cat < g_ncat) {
            if (cat != g_cur_cat) {
                reload_playlist(cat);
                L("tab: loaded %s (%d tracks)", g_cats[g_cur_cat].name, g_nt);
            }
            if (g_nt > 0) {
                g_browse_sel = g_cur;
                g_tab = OV_TAB_TRACKS;
                ov_set_tab(g_tab);
                browse_push();
            } else {
                L("No tracks in %s", g_cats[cat].name);
            }
        }
    } break;
    case GMENU_CIRCLE:
        return -1;
    }
    return 0;
}


static int settings_event(int ev) {
    if (ov_get_about()) {
        if (ev == GMENU_CIRCLE || ev == GMENU_CROSS) {
            ov_set_about(0);
            settings_build();
        }
        return 0;
    }
    int changed = 0;
    int max_sel = 5;
    switch (ev) {
    case GMENU_UP:
        if (g_settings_sel > 0) { g_settings_sel--; changed = 1; }
        break;
    case GMENU_DOWN:
        if (g_settings_sel < max_sel) { g_settings_sel++; changed = 1; }
        break;
    case GMENU_LEFT: case GMENU_RIGHT: {
        int d = (ev == GMENU_RIGHT) ? 1 : -1;
        switch (g_settings_sel) {
        case 0: toggle_shuffle(); changed = 1; break;
        case 1: {
            int tc = ov_theme_count();
            int t = ov_get_theme() + d;
            if (t < 0) t = tc - 1;
            if (t >= tc) t = 0;
            ov_set_theme(t);
            changed = 1;
        } break;
        case 2: g_widget = !g_widget; ov_set_widget(g_widget); changed = 1; break;
        case 3:
            scan_categories();
            reload_playlist(g_cur_cat);
            L("Refreshed: %d tracks", g_nt);
            notify("Rescan complete");
            changed = 1;
            break;
        case 4:
            cover_init();
            ov_reload_icons();
            L("Covers rescanned");
            notify("Covers rescanned");
            changed = 1;
            break;
        }
    } break;
    case GMENU_CROSS:
        switch (g_settings_sel) {
        case 0: toggle_shuffle(); changed = 1; break;
        case 1: {
            int tc = ov_theme_count();
            int t = ov_get_theme() + 1;
            if (t >= tc) t = 0;
            ov_set_theme(t);
            changed = 1;
        } break;
        case 2: g_widget = !g_widget; ov_set_widget(g_widget); changed = 1; break;
        case 3:
            scan_categories();
            reload_playlist(g_cur_cat);
            L("Refreshed: %d tracks", g_nt);
            notify("Rescan complete");
            changed = 1;
            break;
        case 4:
            cover_init();
            ov_reload_icons();
            L("Covers rescanned");
            notify("Covers rescanned");
            changed = 1;
            break;
        case 5:
            ov_set_about(1);
            return 0;
        }
        break;
    case GMENU_CIRCLE:
        return -1;
    }
    if (changed) settings_build();
    return 0;
}

static void browse_push(void) {
    int window = OV_MAX_BROWSE;
    int start = g_browse_sel - window / 2;
    if (start < 0) start = 0;
    if (start + window > g_nt) start = g_nt - window;
    if (start < 0) start = 0;
    int vis = g_nt - start;
    if (vis > window) vis = window;

    int need_thumbs = (start != g_thumb_start);

    char titles[OV_MAX_BROWSE][48];
    char artists[OV_MAX_BROWSE][160];
    char song_titles[OV_MAX_BROWSE][160];
    for (int i = 0; i < vis; i++) {
        char tb[44];
        title_of(g_tracks[start + i], tb, sizeof tb);
        if (need_thumbs) {
            strncpy(artists[i], g_song_ar, 159); artists[i][159] = 0;
            strncpy(song_titles[i], g_song_ti, 159); song_titles[i][159] = 0;
        }
        int idx = start + i;
        int fav = fav_contains(g_tracks[start + i]);
        const char *pre = idx == g_cur ? "> " : (fav ? "* " : "  ");
        snprintf(titles[i], 48, "%s%s", pre, tb);
    }

    if (need_thumbs) {
        cover_clear_thumbs();
        for (int i = 0; i < vis; i++)
            cover_load_thumb(i, g_tracks[start + i], artists[i], song_titles[i]);
        g_thumb_start = start;
    }

    int local_sel = g_browse_sel - start;
    int local_playing = (g_cur >= start && g_cur < start + vis) ? g_cur - start : -1;
    ov_set_browse(titles, vis, local_sel, g_nt, g_cats[g_cur_cat].name);
    ov_set_browse_playing(local_playing);
}

static void menu_build(void) {
    /* legacy text for PUI/network overlay */
    char *t = g_menu_text; int n = 0, sz = (int)sizeof g_menu_text;
    n += snprintf(t + n, sz - n, " GTA6-FM\n\n");

    { int s = g_menu_sel == MI_MODE;
      const char *mode = g_fm_mode ? "FM" : "Offline";
      n += snprintf(t + n, sz - n, s ? " Mode      < %s >\n" : " Mode        %s\n", mode); }

    if (!g_fm_mode) {
        int s = g_menu_sel == MI_CATEGORY;
        n += snprintf(t + n, sz - n, s ? " Category  < %s >\n" : " Category    %s\n",
                    g_cats[g_pending_cat].name);
    } else {
        n += snprintf(t + n, sz - n, "\n");
    }

    { int s = g_menu_sel == MI_ORDER;
      n += snprintf(t + n, sz - n, s ? " Order     < %s >\n" : " Order       %s\n",
                    g_shuffle ? "Random" : "Straight"); }

    { int s = g_menu_sel == MI_THEME;
      n += snprintf(t + n, sz - n, s ? " Theme     < %s >\n" : " Theme       %s\n",
                    ov_theme_name(ov_get_theme())); }

    g_menu_dirty = 1;

    /* structured data for GPU overlay */
    struct ov_menu_item items[MI_COUNT];
    int count = 0;

    snprintf(items[count].label, 32, "Mode");
    snprintf(items[count].value, 48, "%s", g_fm_mode ? "FM" : "Offline");
    count++;

    if (!g_fm_mode) {
        snprintf(items[count].label, 32, "Category");
        snprintf(items[count].value, 48, "%s", g_cats[g_pending_cat].name);
        count++;
    }

    snprintf(items[count].label, 32, "Order");
    snprintf(items[count].value, 48, "%s", g_shuffle ? "Random" : "Straight");
    count++;

    snprintf(items[count].label, 32, "Theme");
    snprintf(items[count].value, 48, "%s", ov_theme_name(ov_get_theme()));
    count++;

    snprintf(items[count].label, 32, "Browse");
    snprintf(items[count].value, 48, "%d tracks", g_nt);
    count++;

    snprintf(items[count].label, 32, "Refresh");
    snprintf(items[count].value, 48, "rescan");
    count++;

    int sel = g_menu_sel;
    if (g_fm_mode && sel >= MI_CATEGORY) sel--;
    ov_set_menu_data(items, count, sel);
}
static void send_menu_state(int visible) {
    if (game_has_bridge()) return;
    uint8_t pay[516]; int32_t vis = visible;
    memcpy(pay, &vis, 4);
    if (visible) {
        menu_build();
        size_t tl = strlen(g_menu_text); if (tl > 508) tl = 508;
        memcpy(pay + 4, g_menu_text, tl + 1);
        pkt(11, pay, 4 + (int)tl + 1);
    } else {
        pkt(11, pay, 4);
    }
}
static int browse_event(int ev) {
    switch (ev) {
    case GMENU_UP:
        if (g_browse_sel > 0) { g_browse_sel--; browse_push(); }
        break;
    case GMENU_DOWN:
        if (g_browse_sel < g_nt - 1) { g_browse_sel++; browse_push(); }
        break;
    case GMENU_LEFT:
        g_browse_sel -= OV_MAX_BROWSE;
        if (g_browse_sel < 0) g_browse_sel = 0;
        browse_push();
        break;
    case GMENU_RIGHT:
        g_browse_sel += OV_MAX_BROWSE;
        if (g_browse_sel >= g_nt) g_browse_sel = g_nt - 1;
        browse_push();
        break;
    case GMENU_CROSS:
        g_browse_play = g_browse_sel;
        L("browse: selected track %d (stay open)", g_browse_sel);
        break;
    case GMENU_CIRCLE:
        g_browse_open = 0;
        ov_set_browse(NULL, 0, 0, 0, NULL);
        menu_build();
        break;
    }
    return 0;
}

static int tab_browse_event(int ev) {
    switch (ev) {
    case GMENU_UP:
        if (g_browse_sel > 0) { g_browse_sel--; browse_push(); }
        break;
    case GMENU_DOWN:
        if (g_browse_sel < g_nt - 1) { g_browse_sel++; browse_push(); }
        break;
    case GMENU_LEFT:
        g_browse_sel -= OV_MAX_BROWSE;
        if (g_browse_sel < 0) g_browse_sel = 0;
        browse_push();
        break;
    case GMENU_RIGHT:
        g_browse_sel += OV_MAX_BROWSE;
        if (g_browse_sel >= g_nt) g_browse_sel = g_nt - 1;
        browse_push();
        break;
    case GMENU_CROSS:
        g_browse_play = g_browse_sel;
        L("tab-browse: selected track %d (stay open)", g_browse_sel);
        break;
    case GMENU_TRIANGLE:
        if (g_browse_sel >= 0 && g_browse_sel < g_nt) {
            const char *path = g_tracks[g_browse_sel];
            fav_toggle(path);
            browse_push();
            L("fav toggle: %s (%s)", path, fav_contains(path) ? "added" : "removed");
        }
        break;
    case GMENU_CIRCLE:
        g_tab = OV_TAB_FOLDERS;
        ov_set_tab(g_tab);
        build_folders();
        return 0;
    }
    return 0;
}

static int tabbed_menu_event(int ev) {
    if (ev == GMENU_L1) {
        g_tab = (g_tab + OV_TAB_COUNT - 1) % OV_TAB_COUNT;
        ov_set_tab(g_tab);
        push_tab_data();
        return 0;
    }
    if (ev == GMENU_R1) {
        g_tab = (g_tab + 1) % OV_TAB_COUNT;
        ov_set_tab(g_tab);
        push_tab_data();
        return 0;
    }
    switch (g_tab) {
    case OV_TAB_FOLDERS:  return folders_event(ev);
    case OV_TAB_TRACKS:   return tab_browse_event(ev);
    case OV_TAB_SETTINGS: return settings_event(ev);
    }
    return 0;
}

static int menu_event(int ev) {
    if (game_has_bridge()) return tabbed_menu_event(ev);

    if (g_browse_open) return browse_event(ev);

    int changed = 0;
    int max_sel = MI_COUNT - 1;
    switch (ev) {
    case GMENU_UP:
        if (g_menu_sel > 0) {
            g_menu_sel--;
            if (g_fm_mode && g_menu_sel == MI_CATEGORY) g_menu_sel--;
            changed = 1;
        }
        break;
    case GMENU_DOWN:
        if (g_menu_sel < max_sel) {
            g_menu_sel++;
            if (g_fm_mode && g_menu_sel == MI_CATEGORY) g_menu_sel++;
            if (g_menu_sel > max_sel) g_menu_sel = max_sel;
            changed = 1;
        }
        break;
    case GMENU_LEFT: case GMENU_RIGHT: {
        int d = (ev == GMENU_RIGHT) ? 1 : -1;
        switch (g_menu_sel) {
        case MI_MODE:
            g_fm_mode = !g_fm_mode;
            if (g_fm_mode) {
                int rc = find_radio_cat();
                if (rc >= 0) g_pending_cat = rc;
            } else {
                if (g_cats[g_pending_cat].type == 1)
                    g_pending_cat = 0;
            }
            changed = 1; break;
        case MI_CATEGORY:
            if (!g_fm_mode) {
                int next = g_pending_cat;
                do { next = (next + g_ncat + d) % g_ncat; }
                while (g_cats[next].type == 1 && next != g_pending_cat);
                g_pending_cat = next;
                changed = 1;
            }
            break;
        case MI_ORDER:
            g_shuffle = !g_shuffle; changed = 1; break;
        case MI_THEME: {
            int tc = ov_theme_count();
            int t = ov_get_theme() + d;
            if (t < 0) t = tc - 1;
            if (t >= tc) t = 0;
            ov_set_theme(t);
            changed = 1;
        } break;
        }
    } break;
    case GMENU_CROSS:
        switch (g_menu_sel) {
        case MI_MODE: g_fm_mode = !g_fm_mode; changed = 1; break;
        case MI_CATEGORY:
            if (!g_fm_mode) {
                int next = g_pending_cat;
                do { next = (next + 1) % g_ncat; }
                while (g_cats[next].type == 1 && next != g_pending_cat);
                g_pending_cat = next;
                changed = 1;
            }
            break;
        case MI_ORDER: g_shuffle = !g_shuffle; changed = 1; break;
        case MI_THEME: {
            int tc = ov_theme_count();
            int t = ov_get_theme() + 1;
            if (t >= tc) t = 0;
            ov_set_theme(t);
            changed = 1;
        } break;
        case MI_BROWSE:
            g_browse_open = 1;
            g_browse_sel = g_cur;
            browse_push();
            L("browse: opened at track %d/%d", g_cur, g_nt);
            return 0;
        case MI_REFRESH:
            scan_categories();
            reload_playlist(g_cur_cat);
            L("refresh: rescanned %d categories, %d tracks", g_ncat, g_nt);
            notify("Rescan complete");
            changed = 1;
            break;
        }
        break;
    case GMENU_CIRCLE:
        return -1;
    }
    if (changed) { L("menu: sel=%d ev=%d", g_menu_sel, ev); send_menu_state(1); menu_build(); ov_set_text(g_menu_text); ov_set_now_playing(g_cats[g_cur_cat].name, g_title); }
    return 0;
}

// ---------------- commands ----------------
enum { C_NONE, C_NEXT, C_PREV, C_STOP, C_RELOAD };
static int g_paused;
static int g_auto_pause;
static int g_custom_active;
static int g_inveh = -1;
static double g_start_time;
static int g_tracks_played;
static int g_stream_errors;
static int g_decode_errors;
static int g_svc_lost;
static int g_game_ok;
static double g_gpoll, g_vpoll;
static void apply_pause(void) {
    int eff = g_user_pause || g_auto_pause;
    if (eff == g_paused) return;
    g_paused = eff;
    L("apply_pause: %s (user=%d auto=%d)", eff ? "PAUSE" : "RESUME", g_user_pause, g_auto_pause);
    pkt(eff ? 6 : 7, NULL, 0);
    if (eff && g_user_pause) {
        char empty[64] = {0};
        pkt(10, empty, 64);
        game_update_name(NULL);
    } else if (!eff && g_title[0]) {
        write_nowplaying(g_title);
        game_update_name(g_title);
    }
}
static void apply_mode(void) {
    g_auto_pause = 0;
    if (g_out_radio)              // plays while a station stream is there to feed
        g_custom_active = pt_active();
    else if (g_game_ok)
        g_custom_active = game_station_is_custom();
    apply_pause();
}
// auto-tune (getting in a car, opening the menu): the Custom station, or with output=radio the GTA6-FM station
// (station=vault); station=tuned plays over whatever is tuned
static void tune_ours(void) {
    if (!g_out_radio) game_tune_custom();
    else if (g_station) game_tune_station();
}
static double g_readd_t, g_wpoll;
static int g_reload_pending;
// wheel label: folder / title / artist, an empty line, then the controls with the game's own button glyphs (as
// VI-Patch: ~INPUT_SCRIPT_LT~ / _RT~ = L2 / R2). Label buffer 192 bytes (game.c ST_LBL_N): title and artist cut to fit.
static void station_label(void) {
    char lbl[320], art[192], tit[192], ctl[128]; const char *ti = g_title, *sep = strstr(g_title, " - ");
    art[0] = 0;
    if (sep) { size_t n = (size_t)(sep - g_title); if (n >= sizeof art) n = sizeof art - 1; memcpy(art, g_title, n); art[n] = 0; ti = sep + 3; }
    snprintf(tit, sizeof tit, "%s", ti);
    snprintf(ctl, sizeof ctl, "~n~~n~~INPUT_SCRIPT_LT~ ~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LS~ Shuffle: %s", g_shuffle ? "On" : "Off");
    const char *nm = g_cats[g_cur_cat].type == 0 ? "GTA6-FM" : g_cats[g_cur_cat].name;
    int room = 191 - (int)strlen(nm) - (int)strlen("~n~~n~") - (int)strlen(ctl);   // for title + artist
    while ((int)(strlen(tit) + strlen(art)) > room) {     // trim the longer one, on a UTF-8 boundary, with ".."
        char *v = strlen(tit) >= strlen(art) ? tit : art; size_t n = strlen(v);
        if (n <= 3) { v[0] = 0; continue; }
        n -= 3; while (n && ((unsigned char)v[n] & 0xC0) == 0x80) n--;
        memcpy(v + n, "..", 3);
    }
    if (g_title[0]) snprintf(lbl, sizeof lbl, art[0] ? "%s~n~%s~n~%s%s" : "%s~n~%s%s%s", nm, tit, art, ctl);
    else snprintf(lbl, sizeof lbl, "%s%s", nm, ctl);
    game_station_label(lbl);
}
static int poll_game(void) {
    double t = now_s();
    if (g_game_ok && g_out_radio && g_station && t - g_wpoll >= 0.05) {   // wheel open on the station: R2 / L2 / L3
        g_wpoll = t;
        int w = game_wheel_pad();
        game_station_live_tick();
        if (w == 1) { L("wheel: R2: next song"); return C_NEXT; }
        if (w == -1) { L("wheel: L2: previous song"); return C_PREV; }
        if (w == 2) toggle_shuffle();
    }
    double interval = g_menu_open ? 0.016 : (game_has_bridge() ? 0.05 : 0.25);
    if (t - g_gpoll < interval) return C_NONE;
    g_gpoll = t;

    if (g_reload_pending) { g_reload_pending = 0; return C_RELOAD; }

    if (g_game_ok && !g_menu_open && t - g_vpoll >= 0.25) {
        g_vpoll = t;
        if (!game_alive()) {
            L("game process died — stopping playback");
            return C_STOP;
        }
        int v = game_in_vehicle();
        if (v >= 0 && v != g_inveh) {
            L("vehicle: %s", v ? "in" : "out");
            ov_diag(v ? "veh:in" : "veh:out");
            if (v && !g_inveh) tune_ours();
            g_inveh = v;
        }
        int was_custom = g_custom_active;
        apply_mode();
        if (g_custom_active && !was_custom) {
            L("Custom station selected -> resume");
            if (g_out_radio && g_track_notify && g_title[0]) notify("\xe2\x99\xaa %s", g_title);
        } else if (!g_custom_active && was_custom) {
            L("Custom station deselected -> pause");
        }
        { static uint32_t prev_sh; uint32_t sh = game_current_station_hash();
          if (sh != prev_sh) {
            const char *sn = game_station_name(sh);
            L("station: hash=%08x name='%s' custom=%d", sh, sn ? sn : "unknown", g_custom_active);
            prev_sh = sh;
          }
        }
    }

    if (!g_game_ok) { static int gk; if (!gk) { gk=1; ov_diag("game:NOT-ok"); } return C_NONE; }
    { static int gk2; if (!gk2) { gk2=1; ov_diag("game:ok-poll"); } }

    /* close any stale PUI overlay from previous instance */
    static int startup_clear;
    if (!startup_clear) { startup_clear = 1; send_menu_state(0); }

    int mev = game_menu_poll(g_menu_open);

    if (mev == GMENU_TOGGLE) {
        g_menu_open = !g_menu_open;
        if (g_menu_open) {
            ov_load_themes();
            ov_reload_icons();
            g_menu_sel = 0;
            g_pending_cat = g_cur_cat;
            g_browse_used = 0;
            tune_ours();
            send_menu_state(1);
            menu_build(); ov_set_text(g_menu_text);
            ov_set_now_playing(g_cats[g_cur_cat].name, g_title);
            if (game_has_bridge()) {
                g_tab = OV_TAB_FOLDERS;
                g_folder_sel = g_cur_cat;
                ov_set_tab(g_tab);
                build_folders();
            }
            ov_set_visible(1);
            ov_render_frame();
            ov_diag("menu:open");
            L("menu opened");
        } else {
            send_menu_state(0);
            ov_set_visible(0);
            ov_set_folders(NULL, 0, 0);
            ov_set_browse(NULL, 0, 0, 0, NULL);
            if (g_pending_cat != g_cur_cat && !g_browse_used) {
                reload_playlist(g_pending_cat);
                L("category: %s (%d tracks)", g_cats[g_cur_cat].name, g_nt);
                g_reload_pending = 1;
            }
            save_settings();
            L("menu closed");
        }
        return C_NONE;
    }
    if (mev == GMENU_QUICK_PAUSE) {
        g_user_pause = !g_user_pause;
        apply_pause();
        if (g_user_pause) {
            ov_deactivate();
        }
        L("quick pause: %s", g_user_pause ? "paused" : "resumed");
        return C_NONE;
    }
    if (g_menu_open) {
        static double g_hb_t;
        double now_hb = now_s();
        if (now_hb - g_hb_t >= 0.1) {
            g_hb_t = now_hb;
            send_menu_state(1);
            menu_build(); ov_set_text(g_menu_text);
            ov_set_now_playing(g_cats[g_cur_cat].name, g_title);
            if (game_has_bridge()) push_tab_data();
            ov_render_frame();
        }
        if (mev) {
            int mrc = menu_event(mev);
            /* song selected in browse — play it, keep menu open */
            if (g_browse_play >= 0) {
                if (g_browse_play >= g_nt) g_browse_play = 0;
                g_reload_pending = 0;
                g_browse_used = 1;
                g_cur = g_browse_play;
                browse_push();
                L("browse: play track %d (menu stays open)", g_browse_play);
                return C_NEXT;
            }
            if (mrc < 0) {
                g_menu_open = 0;
                send_menu_state(0);
                ov_set_visible(0);
                ov_set_folders(NULL, 0, 0);
                ov_set_browse(NULL, 0, 0, 0, NULL);
                if (g_pending_cat != g_cur_cat && !g_browse_used) {
                    reload_playlist(g_pending_cat);
                    L("category: %s (%d tracks)", g_cats[g_cur_cat].name, g_nt);
                    g_reload_pending = 1;
                }
                save_settings();
                L("menu closed (save)");
            }
        }
        return C_NONE;
    }

    if (g_custom_active)
        game_update_name(g_title);   // no-op in station mode (the label is station_label's)
    if (g_out_radio && g_station)
        station_label();
    { static int wd; if (wd<3) { wd++; L("ov-diag: wid=%d paused=%d auto_p=%d", g_widget, g_paused, g_auto_pause); } }
    if (g_widget && !g_paused) {
        static double g_wt;
        if (t - g_wt >= 0.15) {
            g_wt = t;
            ov_set_now_playing(g_cats[g_cur_cat].name, g_title);
            ov_render_widget();
        }
    }
    {
        int pad = game_poll_pad();
        if (pad == 1) return C_NEXT;
        if (pad == -1) return C_PREV;
    }
    if (t - g_readd_t >= 10.0 && !(g_out_radio && g_station)) {
        g_readd_t = t;
        if (game_check_readd()) {
            for (int retry = 0; retry < 15; retry++) {
                if (game_add_custom() == 0) break;
                usleep(2000000);
            }
        }
    }
    return C_NONE;
}
static double g_cmd_t;
static int g_ctl = -1;
static int do_cmd(const char *c) {
    if (!strncmp(c, "shuffle", 7)) { toggle_shuffle(); return C_NONE; }
    if (!strncmp(c, "next", 4)) return C_NEXT;
    if (!strncmp(c, "prev", 4)) return C_PREV;
    if (!strncmp(c, "stop", 4)) return C_STOP;
    if (!strncmp(c, "pause", 5)) { g_user_pause = 1; apply_pause(); }
    else if (!strncmp(c, "resume", 6)) {
        g_user_pause = 0; g_auto_pause = 0;
        g_paused = 0; pkt(7, NULL, 0);
    }
    else if (!strncmp(c, "vol", 3)) { g_volume = atoi(c + 3); set_volume(g_volume); }
    return C_NONE;
}
static void do_diag(struct sockaddr_in *from, socklen_t fl) {
    drain_service_log();
    long svc_q = ping();
    double up = now_s() - g_start_time;
    int ns = 0;
    for (int j = 0; j < g_nt; j++)
        if (vr_is_stream(url_of(g_tracks[j]))) ns++;
    int svc_pid = 0, svc_alive = 0;
    { FILE *pf = fopen("/data/gta6-fm/svc.pid", "r");
      if (pf) { fscanf(pf, "%d", &svc_pid); fclose(pf); }
      if (svc_pid > 0) svc_alive = (kill(svc_pid, 0) == 0); }
    char d[4096];
    int n = snprintf(d, sizeof d,
        "=== GTA6-FM diag ===\n"
        "uptime: %.0fs\n"
        "state: %s (user_pause=%d auto_pause=%d)\n"
        "track: %d/%d  \"%s\"\n"
        "playlist: %d total (%d local, %d streams), shuffle=%d\n"
        "volume: %d\n"
        "game: pid %d, vehicle=%s, custom=%s, caves=%s\n"
        "svc ping: %s (buf=%ld frames)\n"
        "svc pid: %d (alive=%d)\n"
        "tracks played: %d\n"
        "stream errors: %d\n"
        "decode errors: %d\n"
        "svc lost count: %d\n",
        up,
        g_paused ? "paused" : "playing", g_user_pause, g_auto_pause,
        g_cur + 1, g_nt, g_title,
        g_nt, g_nt - ns, ns, g_shuffle,
        g_volume,
        (int)game_get_pid(),
        g_inveh == 1 ? "yes" : g_inveh == 0 ? "no" : "unknown",
        g_custom_active ? "ACTIVE" : "no",
        g_game_ok ? "installed" : "none",
        svc_q >= 0 ? "OK" : "FAIL", svc_q,
        svc_pid, svc_alive,
        g_tracks_played,
        g_stream_errors,
        g_decode_errors,
        g_svc_lost);
    if (g_svclog_count > 0) {
        int total = g_svclog_count < SVCLOG_LINES ? g_svclog_count : SVCLOG_LINES;
        n += snprintf(d + n, sizeof d - n, "--- svc log (last %d) ---\n", total);
        int start = g_svclog_count <= SVCLOG_LINES ? 0 : g_svclog_idx;
        for (int j = 0; j < total && n < (int)sizeof d - 2; j++) {
            int idx = (start + j) % SVCLOG_LINES;
            n += snprintf(d + n, sizeof d - n, "  %s\n", g_svclog[idx]);
        }
    } else {
        n += snprintf(d + n, sizeof d - n, "--- svc log: (empty) ---\n");
    }
    sendto(g_ctl, d, n, 0, (struct sockaddr *)from, fl);
    L("diag requested, replied %d bytes", n);
}
static int poll_cmd(void) {
    int r = C_NONE;
    char c[128];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n;
    while (r == C_NONE && g_ctl >= 0 && (n = recvfrom(g_ctl, c, sizeof c - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &fl)) > 0) {
        c[n] = 0;
        while (n && (c[n - 1] == '\n' || c[n - 1] == '\r')) c[--n] = 0;
        L("ctl: %s", c);
        if (!strncmp(c, "status", 6)) {
            char a[400];
            int m = snprintf(a, sizeof a, "%s %d/%d vol %d %s",
                             g_paused ? "paused" : "playing", g_cur + 1, g_nt,
                             g_volume, g_title);
            sendto(g_ctl, a, m, 0, (struct sockaddr *)&from, fl);
            continue;
        }
        if (!strncmp(c, "diag", 4)) {
            do_diag(&from, fl);
            continue;
        }
        r = do_cmd(c);
    }
    if (r != C_NONE || now_s() - g_cmd_t < 0.5) return r;
    g_cmd_t = now_s();
    drain_service_log();
    FILE *f = fopen(DIR_ "/cmd.txt", "r");
    if (!f) return C_NONE;
    if (!fgets(c, sizeof c, f)) c[0] = 0;
    fclose(f);
    unlink(DIR_ "/cmd.txt");
    return do_cmd(c);
}

// ---------------- loudness leveling (ITU-R BS.1770) ----------------
#define LOUD_CACHE DIR_ "/loudness.txt"
static double g_lufs[MAXT];
static double g_dur[MAXT];
static long g_fsize[MAXT];
static long fsize_of(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_size; }
static float track_gain(int i) {
    if (g_target == 0) return 1.0f;
    double l = i >= 0 && i < g_nt ? g_lufs[i] : 0, db;
    if (l > -99 && l < 0) db = g_target - l;
    else db = g_target + 8;
    if (db < -24) db = -24;
    if (db > 6) db = 6;
    return (float)pow(10, db / 20);
}
static struct {
    int track; vr_dec *d; unsigned rate, ch, hop, in_hop;
    double b[3], a[3], ha[3], z[2][4], acc, *sub; size_t nsub, cap; long total;
} g_m = { .track = -1 };
static void meter_open(int i) {
    memset(&g_m, 0, sizeof g_m);
    g_m.track = i;
    if (!(g_m.d = vr_open(g_tracks[i], &g_m.rate, &g_m.ch)) || !g_m.rate) return;
    double fs = g_m.rate, f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
    double K = sin(M_PI * f0 / fs) / cos(M_PI * f0 / fs), Vh = pow(10, G / 20), Vb = pow(Vh, 0.4996667741545416), a0 = 1 + K / Q + K * K;
    g_m.b[0] = (Vh + Vb * K / Q + K * K) / a0; g_m.b[1] = 2 * (K * K - Vh) / a0; g_m.b[2] = (Vh - Vb * K / Q + K * K) / a0;
    g_m.a[1] = 2 * (K * K - 1) / a0; g_m.a[2] = (1 - K / Q + K * K) / a0;
    f0 = 38.13547087602444; Q = 0.5003270373238773;
    K = sin(M_PI * f0 / fs) / cos(M_PI * f0 / fs); a0 = 1 + K / Q + K * K;
    g_m.ha[1] = 2 * (K * K - 1) / a0; g_m.ha[2] = (1 - K / Q + K * K) / a0;
    g_m.hop = g_m.rate / 10;
}
static double gated(void) {
    double sum = 0, g = 0; size_t nb = 0, ng = 0;
    for (size_t i = 3; i < g_m.nsub; i++) {
        double p = (g_m.sub[i] + g_m.sub[i - 1] + g_m.sub[i - 2] + g_m.sub[i - 3]) / 4;
        if (-0.691 + 10 * log10(p + 1e-20) > -70) { sum += p; nb++; }
    }
    if (!nb) return -100;
    double rel = -0.691 + 10 * log10(sum / nb) - 10;
    for (size_t i = 3; i < g_m.nsub; i++) {
        double p = (g_m.sub[i] + g_m.sub[i - 1] + g_m.sub[i - 2] + g_m.sub[i - 3]) / 4, l = -0.691 + 10 * log10(p + 1e-20);
        if (l > -70 && l > rel) { g += p; ng++; }
    }
    return ng ? -0.691 + 10 * log10(g / ng) : -100;
}
static void meter_finish(void) {
    int i = g_m.track;
    double l = g_m.d ? gated() : -100;
    if (g_m.d) vr_close(g_m.d);
    free(g_m.sub);
    g_lufs[i] = l;
    FILE *f = fopen(LOUD_CACHE, "a");
    if (f) { fprintf(f, "%.2f %ld %s\n", l, g_fsize[i], g_tracks[i]); fclose(f); }
    L("loudness: %.1f LUFS: %s", l, g_tracks[i]);
    memset(&g_m, 0, sizeof g_m); g_m.track = -1;
}
static void meter_step(void) {
    if (g_target == 0) return;
    if (g_m.track < 0) {
        for (int k = 0; k < g_nt && g_m.track < 0; k++) {
            int i = (g_cur + k) % g_nt;
            if (vr_is_stream(url_of(g_tracks[i]))) continue;
            if (g_lufs[i] != 0) continue;
            meter_open(i);
            if (!g_m.d) meter_finish();
            else break;
        }
        if (g_m.track < 0) return;
    }
    static int16_t mbuf[2048 * 8];
    for (int chunk = 0; chunk < 8; chunk++) {
        long n = vr_read(g_m.d, mbuf, 2048);
        if (n <= 0) { meter_finish(); return; }
        g_m.total += n;
        unsigned chs = g_m.ch > 2 ? 2 : g_m.ch;
        for (long i = 0; i < n; i++) {
            for (unsigned c = 0; c < chs; c++) {
                double x = mbuf[i * g_m.ch + c] / 32768.0, *z = g_m.z[c];
                double y1 = g_m.b[0] * x + z[0];
                z[0] = g_m.b[1] * x - g_m.a[1] * y1 + z[1];
                z[1] = g_m.b[2] * x - g_m.a[2] * y1;
                double y2 = y1 + z[2];
                z[2] = -2 * y1 - g_m.ha[1] * y2 + z[3];
                z[3] = y1 - g_m.ha[2] * y2;
                g_m.acc += y2 * y2;
            }
            if (++g_m.in_hop == g_m.hop) {
                if (g_m.nsub == g_m.cap) {
                    size_t cap = g_m.cap ? g_m.cap * 2 : 4096; double *np = realloc(g_m.sub, cap * sizeof *np);
                    if (!np) { meter_finish(); return; }
                    g_m.sub = np; g_m.cap = cap;
                }
                g_m.sub[g_m.nsub++] = g_m.acc / g_m.hop * (chs == 1 ? 2 : 1);
                g_m.acc = 0; g_m.in_hop = 0;
            }
        }
    }
}
static void load_loudness(void) {
    for (int i = 0; i < g_nt; i++) g_fsize[i] = fsize_of(g_tracks[i]);
    FILE *f = fopen(LOUD_CACHE, "r"); char line[700]; int hit = 0;
    while (f && fgets(line, sizeof line, f)) {
        double l; long sz; int off = 0;
        if (sscanf(line, "%lf %ld %n", &l, &sz, &off) < 2 || !off) continue;
        for (char *q = line; *q; q++) if (*q == '\r' || *q == '\n') { *q = 0; break; }
        for (int i = 0; i < g_nt; i++)
            if (!strcmp(g_tracks[i], line + off) && g_fsize[i] == sz) { g_lufs[i] = l; hit++; }
    }
    if (f) fclose(f);
    int rg_hit = 0;
    for (int i = 0; i < g_nt; i++) {
        if (g_lufs[i] == 0) {
            double rg = tg_replaygain(g_tracks[i]);
            if (rg != 0) { g_lufs[i] = rg; rg_hit++; }
        }
    }
    L("loudness: target %.1f LUFS, %d cached + %d replaygain of %d songs", g_target, hit, rg_hit, g_nt);
}

static int wait_room(void) {
    for (;;) {
        int c = poll_cmd();
        if (!c) c = poll_game();
        if (c) return c;
        if (g_paused) {
            /* still poll game state so we detect vehicle entry and menu */
            if (!c) poll_game();
            meter_step(); usleep(20000); continue;
        }
        long q = ping();
        if (q < 0) {
            g_svc_lost++;
            if (g_svc_lost <= 3 || (g_svc_lost % 100) == 0)
                L("ping failed (svc_lost=%d)", g_svc_lost);
            return C_NONE;
        }
        if (q < HIGH) return C_NONE;
        meter_step();
        usleep(20000);
    }
}

static float g_lvl, g_lim = 1;
static int play(const char *path) {
    unsigned rate = 0, ch = 0;
    vr_dec *d = vr_open(path, &rate, &ch);
    if (!d) {
        L("cannot open %s", path);
        g_decode_errors++;
        usleep(500000);
        int pending = poll_cmd();
        return pending ? pending : C_NEXT;
    }
    g_tracks_played++;
    title_of(path, g_title, sizeof g_title);
    if (!cover_load_for_track(path) && !cover_load_for_track_name(g_song_ar, g_song_ti)) {
        const char *bn = strrchr(path, '/');
        char stem[128];
        snprintf(stem, sizeof stem, "%s", bn ? bn + 1 : path);
        char *dot = strrchr(stem, '.'); if (dot) *dot = 0;
        char *num = stem;
        while (*num && (*num == ' ' || (*num >= '0' && *num <= '9') || *num == '.')) num++;
        if (*num) cover_load_for_track_name(NULL, num);
    }
    if (!g_paused)
        write_nowplaying(g_title);
    if (g_track_notify && g_out_radio && pt_active()) notify("\xe2\x99\xaa %s", g_title);
    if (g_wheel_art) wheel_art_track(path);
    g_lvl = track_gain(g_cur);
    L("playing %s (%u Hz, %u ch) level %.2f", path, rate, ch, g_lvl);
    unsigned long long total_frames = vr_length(d);
    int total_s = rate ? (int)(total_frames / rate) : 0;
    unsigned long long decoded_frames = 0;
    int last_elapsed = -1;
    if (total_s > 0)
        ov_set_now_playing_time(0, total_s);
    static int16_t in[CHUNK * 8];
    static int16_t out[PKT * 2];
    static float outf[PKT * 2];
    rs_t rs;
    if (rs_open(&rs, rate, CHUNK)) { L("cannot play %u Hz", rate); vr_close(d); return C_NONE; }
    int k = 0, end = 0, cmd = C_NONE;
    while (!end) {
        long got = vr_read(d, in, CHUNK);
        if (got > 0) {
            rs_push(&rs, in, got, ch);
            decoded_frames += got;
            if (total_s > 0) {
                int elapsed = (int)(decoded_frames / rate);
                if (elapsed != last_elapsed) {
                    ov_set_now_playing_time(elapsed, total_s);
                    last_elapsed = elapsed;
                }
            }
        }
        else { rs_flush(&rs); end = 1; }
        for (int n; (n = rs_pull(&rs, outf + 2 * k, PKT - k)) > 0;) {
            if ((k += n) == PKT) {
                if ((cmd = wait_room())) goto done;
                float g0 = g_lvl, g1 = g_lvl + (track_gain(g_cur) - g_lvl) * 0.02f, peak = 0;
                for (int j = 0; j < PKT * 2; j++) { float v = fabsf(outf[j]) * g1; if (v > peak) peak = v; }
                if (peak * g_lim > 30000.0f) g_lim = 30000.0f / peak;
                for (int j = 0; j < PKT; j++) {
                    float g = (g0 + (g1 - g0) * j / PKT) * g_lim;
                    for (int c = 0; c < 2; c++) { float v = outf[2 * j + c] * g; out[2 * j + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
                }
                g_lvl = g1; g_lim += (1.0f - g_lim) * 0.002f;
                pkt(2, out, PKT * 4);
                k = 0;
            }
        }
    }
    if (k) {
        for (int j = 0; j < k * 2; j++) {
            float v = outf[j] * g_lvl * g_lim;
            out[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        pkt(2, out, k * 4);
    }
done:
    ov_set_now_playing_time(0, 0);
    rs_close(&rs);
    vr_close(d);
    return cmd;
}

// copy of url for the log with any api_key=/ApiKey= value masked
static const char *redact(const char *url) {
    static char b[1024];
    snprintf(b, sizeof b, "%s", url);
    const char *keys[] = {"api_key=", "ApiKey=", "Token="};
    for (int k = 0; k < 3; k++)
        for (char *p = strstr(b, keys[k]); p; p = strstr(p, keys[k])) {
            p += strlen(keys[k]);
            char *e = p; while (*e && *e != '&') e++;
            memmove(p + 5, e, strlen(e) + 1); memcpy(p, "<key>", 5); p += 5;
        }
    return b;
}

static int play_stream(const char *url) {
    unsigned rate = 0, ch = 0;
    char stitle[256];
    vr_stream *s = vr_stream_open(url, &rate, &ch, stitle, sizeof stitle);
    if (!s) {
        L("cannot open stream %s", redact(url));
        g_stream_errors++;
        usleep(500000);
        int pending = poll_cmd();
        return pending ? pending : C_NEXT;
    }
    g_tracks_played++;
    ov_set_now_playing_time(0, 0);
    if (!g_title[0])
        snprintf(g_title, sizeof g_title, "%s", stitle);
    if (!cover_load_remote(url))
        cover_load_for_station(g_title);
    if (!g_paused)
        write_nowplaying(g_title);
    L("streaming %s (%u Hz, %u ch)", redact(url), rate, ch);
    if (g_wheel_art) wheel_art_track(url);
    if (g_track_notify && g_out_radio && pt_active()) notify("\xe2\x99\xaa %s", g_title);
    static int16_t in[CHUNK * 8];
    static int16_t out[PKT * 2];
    static float outf[PKT * 2];
    rs_t rs;
    if (rs_open(&rs, rate, CHUNK)) { L("cannot resample %u Hz stream", rate); vr_stream_close(s); return C_NONE; }
    int k = 0, cmd = C_NONE;
    int title_cnt = 0;
    for (;;) {
        long got = vr_stream_read(s, in, CHUNK);
        if (got <= 0) break;
        rs_push(&rs, in, got, ch);
        for (int n; (n = rs_pull(&rs, outf + 2 * k, PKT - k)) > 0;) {
            if ((k += n) == PKT) {
                if ((cmd = wait_room())) goto done;
                for (int j = 0; j < PKT * 2; j++) {
                    float v = outf[j];
                    out[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
                }
                pkt(2, out, PKT * 4);
                k = 0;
            }
        }
        if (++title_cnt >= 50) {
            title_cnt = 0;
            const char *t = vr_stream_title(s);
            if (t[0] && strcmp(g_title, t)) {
                snprintf(g_title, sizeof g_title, "%s", t);
                if (!g_paused)
                    write_nowplaying(g_title);
                L("now playing: %s", g_title);
            }
        }
    }
    if (k) {
        for (int j = 0; j < k * 2; j++) {
            float v = outf[j];
            out[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        pkt(2, out, k * 4);
    }
done:
    L("stream ended (%s)", vr_stream_alive(s) ? "command" : "disconnected");
    rs_close(&rs);
    vr_stream_close(s);
    return cmd;
}

void kwrap_enable(void);
int main(void) {
    kwrap_enable();
    mkdir(DIR_, 0777);
    mkdir(DIR_ "/icons", 0777);
    { struct stat st;
      if (stat(DIR_ "/icons/Radio.png", &st) != 0) {
          FILE *f = fopen(DIR_ "/icons/Radio.png", "wb");
          if (f) { fwrite(radio_icon_png, 1, RADIO_ICON_PNG_SIZE, f); fclose(f); }
      }
    }
    g_log = fopen(DIR_ "/radio.log", "w");
    g_start_time = now_s();
    L("GTA6-FM v3.0");
    notify("GTA6-FM loaded — waiting for GTA VI");

    {
        FILE *lf = fopen(DIR_ "/radio.lock", "r");
        if (lf) {
            int old_pid = 0;
            fscanf(lf, "%d", &old_pid);
            fclose(lf);
            int old_svc = 0;
            { FILE *sf = fopen(DIR_ "/svc.pid", "r");
              if (sf) { fscanf(sf, "%d", &old_svc); fclose(sf); } }
            if (old_svc > 0 && old_svc != (int)getpid() && kill(old_svc, 0) == 0) {
                L("killing old service pid %d", old_svc);
                kill(old_svc, 9);
                for (int w = 0; w < 10; w++) {
                    usleep(200000);
                    if (kill(old_svc, 0) != 0) break;
                    kill(old_svc, 9);
                }
                L("old svc %d alive=%d", old_svc, kill(old_svc, 0) == 0);
            }
            if (old_pid > 0 && old_pid != (int)getpid() && kill(old_pid, 0) == 0) {
                L("replacing old instance pid %d", old_pid);
                { int s = socket(AF_INET, SOCK_DGRAM, 0);
                  if (s >= 0) {
                    struct sockaddr_in a; memset(&a, 0, sizeof a);
                    a.sin_family = AF_INET;
                    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    a.sin_port = htons(9112);
                    sendto(s, "stop", 4, 0, (struct sockaddr *)&a, sizeof a);
                    close(s);
                  }
                }
                usleep(500000);
                kill(old_pid, 9);
                for (int w = 0; w < 20; w++) {
                    usleep(500000);
                    if (kill(old_pid, 0) != 0) break;
                    kill(old_pid, 9);
                }
                L("old pid %d alive=%d", old_pid, kill(old_pid, 0) == 0);
            }
            unlink(DIR_ "/radio.lock");
        }
        lf = fopen(DIR_ "/radio.lock", "w");
        if (lf) { fprintf(lf, "%d\n", (int)getpid()); fclose(lf); }
    }

    g_logsock = socket(AF_INET, SOCK_DGRAM, 0);
    { int one = 1; setsockopt(g_logsock, SOL_SOCKET, 0x0004/*SO_REUSEADDR*/, &one, sizeof one);
      setsockopt(g_logsock, SOL_SOCKET, 0x0200/*SO_REUSEPORT*/, &one, sizeof one);
      struct sockaddr_in la; memset(&la, 0, sizeof la);
      la.sin_family = AF_INET; la.sin_port = htons(9119); la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      if (bind(g_logsock, (struct sockaddr *)&la, sizeof la)) { L("log relay port 9119 busy"); close(g_logsock); g_logsock = -1; } }

    g_ctl = socket(AF_INET, SOCK_DGRAM, 0);
    { int one = 1; setsockopt(g_ctl, SOL_SOCKET, 0x0004/*SO_REUSEADDR*/, &one, sizeof one);
      setsockopt(g_ctl, SOL_SOCKET, 0x0200/*SO_REUSEPORT*/, &one, sizeof one); }
    struct sockaddr_in ca;
    memset(&ca, 0, sizeof ca);
    ca.sin_family = AF_INET;
    ca.sin_port = htons(9112);
    ca.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_ctl, (struct sockaddr *)&ca, sizeof ca)) {
        ca.sin_port = htons(9122);
        if (bind(g_ctl, (struct sockaddr *)&ca, sizeof ca)) { L("control ports 9112/9122 busy: cmd.txt only"); close(g_ctl); g_ctl = -1; }
        else L("control port 9112 busy: using 9122");
    }

    load_settings();
    load_buttons();
    ov_set_widget(g_widget);
    cover_init();
    cover_set_remote(jf_is_track, jf_image);
    scan_categories();
    L("%d categories:", g_ncat);
    for (int c = 0; c < g_ncat; c++)
        L("  [%d] %s (type %d)", c, g_cats[c].name, g_cats[c].type);
    int resume_track = load_resume();
    if (!resume_track) {                          // first run: the Jellyfin folder if it is set up, else All
        int jc = find_cat(6);
        if (jc >= 0) reload_playlist(jc);
        if (!g_nt) reload_playlist(0);
    }
    if (!g_nt) { L("no music or stations found in " DIR_); return 1; }
    { int ns = 0; for (int j = 0; j < g_nt; j++) if (vr_is_stream(url_of(g_tracks[j]))) ns++;
      L("%d tracks (%d local, %d stations), shuffle %d, volume %d",
        g_nt, g_nt - ns, ns, g_shuffle, g_volume);
      for (int j = 0; j < g_nt; j++) {
          char tb[128];
          title_of(g_tracks[j], tb, sizeof tb);
          L("  [%d] %s %s", j, vr_is_stream(url_of(g_tracks[j])) ? "STREAM" : "LOCAL ", tb);
      }
    }
    load_loudness();

    if (!g_out_radio && vr_inject_service(Ls) < 0) { L("speaker service could not start"); return 1; }

    // game integration: wait for GTA VI, inject Custom station, install caves
    L("waiting for GTA VI...");
    for (;;) {
        if (game_init(L) == 0) break;
        L("game: GTA VI not running, retrying in 5s...");
        for (int w = 0; w < 10; w++) {
            usleep(500000);
            if (g_ctl >= 0) {
                char cb[128];
                ssize_t cn = recv(g_ctl, cb, sizeof cb - 1, MSG_DONTWAIT);
                if (cn > 0) {
                    cb[cn] = 0;
                    if (!strncmp(cb, "stop", 4)) {
                        L("stop during game wait");
                        unlink(DIR_ "/radio.lock");
                        return 0;
                    }
                }
            }
        }
    }
    if (game_has_bridge()) {
        L("game: MVFG detected, waiting for bridge init...");
        notify("Waiting for MVFG bridge...");
        game_wait_bridge();
    }

    L("game: waiting for radio wheel...");

    int st_mode = g_out_radio && g_station;   // station mode: no Custom station, just the radio object
    for (int retry = 0; retry < 30; retry++) {
        if ((st_mode ? game_wait_obj() : game_add_custom()) == 0) break;
        if (retry == 29) L(st_mode ? "game: radio object not ready after 60s" : "game: could not inject Custom station after 60s");
        usleep(2000000);
    }
    if (game_install_caves() == 0) {
        g_game_ok = 1;
        int co = game_coexist_info();
        if (co & 1) L("game: coexistence — VI-Patch detected, reusing caves");
        if (co & 2) L("game: coexistence — MVFG detected, clone relocated, caves skipped");
        L("game: radio wheel + caves installed");
        game_dump_stations();
        notify(co ? "FM injected (coexist)" : "FM injected");
    } else {
        L("game: caves failed, playing without auto-switch");
        notify("FM injected");
    }

    if (g_out_radio) {
        if (g_station && g_game_ok) {     // before the injector starts, so it never feeds another station
            uint64_t d = game_station_setup();
            if (d) { pt_only(d); L("output: only on the GTA6-FM station 0x%llx (The Vault)", (unsigned long long)d); notify("GTA6-FM is on the radio wheel"); }
            if (d && wheel_art_start(L) == 0) { g_wheel_art = 1; L("wheel art: album art thread on"); }
        }
        if (pt_start(game_get_pid(), L)) { notify("radio passthrough could not start"); return 1; }
        L("output: through the game's radio (passthrough), pid %d", (int)game_get_pid());
    }
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200 * 1000};
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    memset(&g_to, 0, sizeof g_to);
    g_to.sin_family = AF_INET;
    g_to.sin_port = htons(9110);
    g_to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    set_volume(g_volume);
    pkt_begin(game_get_pid() > 0 ? game_get_pid() : 0);
    L("BEGIN sent with game pid %d", (int)game_get_pid());
    apply_mode();

    int i = resume_track > 0 ? resume_track - 1 : 0;
    for (;;) {
        if (g_browse_play >= 0 && g_browse_play < g_nt) {
            i = g_browse_play;
            g_browse_play = -1;
            g_reload_pending = 0;
            pkt(8, NULL, 0);
            g_user_pause = 0; g_auto_pause = 0; g_paused = 0;
            pkt(7, NULL, 0);
            L("browse: jumping to track %d", i);
        } else if (g_browse_play >= g_nt) {
            L("browse: index %d out of range (nt=%d), clearing", g_browse_play, g_nt);
            g_browse_play = -1;
        }
        if (i >= g_nt) i = 0;
        g_cur = i;
        save_resume();
        const char *turl = url_of(g_tracks[i]);
        title_of(g_tracks[i], g_title, sizeof g_title);
        int c = vr_is_stream(turl) ? play_stream(turl) : play(turl);
        if (c == C_STOP) break;
        if (c == C_RELOAD) { i = 0; pkt(8, NULL, 0); continue; }
        if (c == C_NEXT || c == C_PREV) pkt(8, NULL, 0);
        i = c == C_PREV ? (g_cur + g_nt - 1) % g_nt : (g_cur + 1) % g_nt;   // g_cur may have moved (shuffle toggle)
    }
    pkt(8, NULL, 0);
    pkt(3, NULL, 0);
    if (g_wheel_art) wheel_art_stop();
    if (g_game_ok) game_cleanup_caves();
    unlink(DIR_ "/radio.lock");
    drain_service_log();
    return 0;
}
