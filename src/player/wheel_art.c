// Album art on the radio wheel: for each Jellyfin track, fetch its cover (else its album's, jf_image), make it
// 256x256, encode it as BC7 and hand it to game_icon_set (The Vault's icon texture). Other tracks get The Vault's own
// icon back. Runs in its own thread so the audio never waits.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "wheel_art.h"
#include "game.h"
#include "jellyfin.h"

#define STBI_NO_STDIO                                       // the implementation is in cover_art.c
#include "../third_party/stb_image.h"

#define N 256

static void (*g_log)(const char *fmt, ...);
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static char g_want[1024];                 // stream url of the track whose cover is wanted
static int g_seq, g_done_seq;
static atomic_int g_quit, g_running;
static pthread_t g_th;

// ---- BC7 mode 6 (one subset, RGBA 7+7 bit endpoints with a p-bit each, 4-bit indices) ----
static const int W4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };

static void put(uint8_t *o, int *bit, uint32_t v, int n) {
    for (int i = 0; i < n; i++, (*bit)++) if ((v >> i) & 1) o[*bit >> 3] |= (uint8_t)(1 << (*bit & 7));
}
// endpoint v[4] (0..255) -> 7-bit c[4] + p, chosen for the smallest error; e = the decoded endpoint
static void quant(const float v[4], int c[4], int *p, int e[4]) {
    int best = 1 << 30;
    for (int pp = 0; pp < 2; pp++) {
        int cc[4], ee[4], err = 0;
        for (int k = 0; k < 4; k++) {
            int q = (int)((v[k] - pp) / 2.0f + 0.5f);
            if (q < 0) q = 0; if (q > 127) q = 127;
            cc[k] = q; ee[k] = (q << 1) | pp;
            int d = ee[k] - (int)(v[k] + 0.5f); err += d * d;
        }
        if (err < best) { best = err; *p = pp; memcpy(c, cc, sizeof cc); memcpy(e, ee, sizeof ee); }
    }
}
static void bc7_block(const uint8_t px[16][4], uint8_t out[16]) {
    float mean[4] = {0}, cov[4][4] = {{0}};
    for (int i = 0; i < 16; i++) for (int k = 0; k < 4; k++) mean[k] += px[i][k] / 16.0f;
    for (int i = 0; i < 16; i++) for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++)
        cov[a][b] += (px[i][a] - mean[a]) * (px[i][b] - mean[b]);
    float ax[4] = { 1, 1, 1, 0.25f };                       // principal axis by power iteration
    for (int it = 0; it < 8; it++) {
        float nx[4] = {0}, m = 0;
        for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) nx[a] += cov[a][b] * ax[b];
        for (int a = 0; a < 4; a++) if (nx[a] * nx[a] > m) m = nx[a] * nx[a];
        if (m < 1e-6f) break;
        float s = 1.0f / __builtin_sqrtf(m);
        for (int a = 0; a < 4; a++) ax[a] = nx[a] * s;
    }
    float tmin = 1e9f, tmax = -1e9f, l2 = 0;
    for (int a = 0; a < 4; a++) l2 += ax[a] * ax[a];
    for (int i = 0; i < 16; i++) {
        float t = 0;
        for (int a = 0; a < 4; a++) t += (px[i][a] - mean[a]) * ax[a];
        t /= l2 > 1e-6f ? l2 : 1;
        if (t < tmin) tmin = t; if (t > tmax) tmax = t;
    }
    if (l2 <= 1e-6f) tmin = tmax = 0;
    float v0[4], v1[4];
    for (int a = 0; a < 4; a++) {
        v0[a] = mean[a] + tmin * ax[a]; v1[a] = mean[a] + tmax * ax[a];
        if (v0[a] < 0) v0[a] = 0; if (v0[a] > 255) v0[a] = 255;
        if (v1[a] < 0) v1[a] = 0; if (v1[a] > 255) v1[a] = 255;
    }
    int c0[4], c1[4], p0, p1, e0[4], e1[4];
    quant(v0, c0, &p0, e0); quant(v1, c1, &p1, e1);
    int pal[16][4], idx[16];
    for (int j = 0; j < 16; j++) for (int a = 0; a < 4; a++) pal[j][a] = ((64 - W4[j]) * e0[a] + W4[j] * e1[a] + 32) >> 6;
    for (int i = 0; i < 16; i++) {
        int best = 1 << 30, bj = 0;
        for (int j = 0; j < 16; j++) {
            int d = 0;
            for (int a = 0; a < 4; a++) { int x = pal[j][a] - px[i][a]; d += x * x; }
            if (d < best) { best = d; bj = j; }
        }
        idx[i] = bj;
    }
    if (idx[0] & 8) {                                       // anchor index has 3 bits: its top bit must be 0
        int t[4]; memcpy(t, c0, sizeof t); memcpy(c0, c1, sizeof t); memcpy(c1, t, sizeof t);
        int tp = p0; p0 = p1; p1 = tp;
        for (int i = 0; i < 16; i++) idx[i] = 15 - idx[i];
    }
    memset(out, 0, 16);
    int bit = 0;
    put(out, &bit, 1u << 6, 7);
    for (int a = 0; a < 4; a++) { put(out, &bit, (uint32_t)c0[a], 7); put(out, &bit, (uint32_t)c1[a], 7); }
    put(out, &bit, (uint32_t)p0, 1); put(out, &bit, (uint32_t)p1, 1);
    put(out, &bit, (uint32_t)idx[0], 3);
    for (int i = 1; i < 16; i++) put(out, &bit, (uint32_t)idx[i], 4);
}
// The Vault's icon texture is GPU-swizzled: block (x, y) of the 64x64 blocks sits at block address bits
// y0 y1 x0 x1 y2 x2 y3 x3 x4 x5 y4 y5 (bit 0 first). Found from the game's own icon (decodes cleanly only this way).
static uint32_t swz(uint32_t x, uint32_t y) {
    return ((y & 1) << 0) | ((y >> 1 & 1) << 1) | ((x & 1) << 2) | ((x >> 1 & 1) << 3) | ((y >> 2 & 1) << 4) |
           ((x >> 2 & 1) << 5) | ((y >> 3 & 1) << 6) | ((x >> 3 & 1) << 7) | ((x >> 4 & 1) << 8) | ((x >> 5 & 1) << 9) |
           ((y >> 4 & 1) << 10) | ((y >> 5 & 1) << 11);
}
static void bc7_encode(const uint8_t *rgba, uint8_t *out) {   // N x N RGBA -> (N/4)^2 blocks in the texture's order
    uint8_t px[16][4];
    for (int by = 0; by < N / 4; by++)
        for (int bx = 0; bx < N / 4; bx++) {
            for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++)
                memcpy(px[y * 4 + x], rgba + ((by * 4 + y) * N + bx * 4 + x) * 4, 4);
            bc7_block(px, out + swz((uint32_t)bx, (uint32_t)by) * 16);
        }
}

// ---- fetch + decode ----
// cover of the track, else of its album; -> N x N RGBA (centre square, bilinear)
static int fetch(const char *url, uint8_t *rgba) {
    if (!jf_is_track(url)) return -1;
    long len = 0;
    uint8_t *img = (uint8_t *)jf_image(url, N, &len);
    if (!img) return -2;
    int w = 0, h = 0, n = 0;
    uint8_t *px = stbi_load_from_memory(img, (int)len, &w, &h, &n, 4);
    free(img);
    if (!px || w < 1 || h < 1) { if (px) stbi_image_free(px); return -3; }
    int s = w < h ? w : h, ox = (w - s) / 2, oy = (h - s) / 2;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float fx = (x + 0.5f) * s / N - 0.5f + ox, fy = (y + 0.5f) * s / N - 0.5f + oy;
            int x0 = (int)fx, y0 = (int)fy; if (fx < 0) { fx = 0; x0 = 0; } if (fy < 0) { fy = 0; y0 = 0; }
            int x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
            float ax = fx - x0, ay = fy - y0;
            for (int c = 0; c < 4; c++) {
                float v = (1 - ay) * ((1 - ax) * px[(y0 * w + x0) * 4 + c] + ax * px[(y0 * w + x1) * 4 + c]) +
                          ay * ((1 - ax) * px[(y1 * w + x0) * 4 + c] + ax * px[(y1 * w + x1) * 4 + c]);
                rgba[(y * N + x) * 4 + c] = (uint8_t)(v + 0.5f);
            }
            rgba[(y * N + x) * 4 + 3] = 255;
        }
    stbi_image_free(px);
    return 0;
}

static void *thread(void *arg) {
    static uint8_t rgba[N * N * 4], bc7[N * N];
    int last_tick = 0;
    while (!atomic_load(&g_quit)) {
        char url[1024]; int seq;
        pthread_mutex_lock(&g_mx); seq = g_seq; snprintf(url, sizeof url, "%s", g_want); pthread_mutex_unlock(&g_mx);
        if (seq != g_done_seq) {
            g_done_seq = seq;
            int r = fetch(url, rgba);
            if (seq != g_seq) continue;                     // already skipped to another track
            if (r == 0) { bc7_encode(rgba, bc7); game_icon_set(bc7); if (g_log) g_log("wheel art: album art on the wheel icon"); }
            else { game_icon_set(NULL); if (g_log && r != -1) g_log("wheel art: none for this track (%d): The Vault icon", r); }
        }
        if (++last_tick >= 10) { last_tick = 0; game_icon_tick(); }
        usleep(100000);
    }
    return arg;
}

int wheel_art_start(void (*log)(const char *fmt, ...)) {
    g_log = log;
    atomic_store(&g_quit, 0);
    if (pthread_create(&g_th, NULL, thread, NULL)) return -1;
    atomic_store(&g_running, 1);
    return 0;
}
void wheel_art_track(const char *stream_url) {
    pthread_mutex_lock(&g_mx);
    snprintf(g_want, sizeof g_want, "%s", stream_url);
    g_seq++;
    pthread_mutex_unlock(&g_mx);
}
void wheel_art_stop(void) {
    if (!atomic_load(&g_running)) return;
    atomic_store(&g_quit, 1);
    pthread_join(g_th, NULL);
    atomic_store(&g_running, 0);
    game_icon_set(NULL);                                    // the game's own Vault icon back
}
