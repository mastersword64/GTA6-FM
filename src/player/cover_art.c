#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "../third_party/stb_image.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include "cover_art.h"
#include "default_station_art.h"

static uint32_t g_pixels[COVER_SZ * COVER_SZ];
static int g_ready;
static char g_last_dir[256];

#define THUMB_SZ    60
#define THUMB_SLOTS 12
static uint32_t g_thumbs[THUMB_SLOTS][THUMB_SZ * THUMB_SZ];
static int      g_thumb_ok[THUMB_SLOTS];

void cover_init(void) { g_ready = 0; g_last_dir[0] = 0; }
void cover_clear(void) { g_ready = 0; g_last_dir[0] = 0; }
int  cover_ready(void) { return g_ready; }
const uint32_t *cover_pixels(void) { return g_ready ? g_pixels : NULL; }

static uint8_t *load_file(const char *path, int *sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 16 || st.st_size > 8 * 1024 * 1024) { close(fd); return NULL; }
    uint8_t *buf = malloc((size_t)st.st_size);
    if (!buf) { close(fd); return NULL; }
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (n != (ssize_t)st.st_size) { free(buf); return NULL; }
    *sz = (int)st.st_size;
    return buf;
}

static void centre_crop_scale_to(uint32_t *dst, const uint8_t *src, int sw, int sh, int sc) {
    int crop = sw < sh ? sw : sh;
    int ox = (sw - crop) / 2, oy = (sh - crop) / 2;
    for (int dy = 0; dy < COVER_SZ; dy++) {
        int sy = oy + dy * crop / COVER_SZ;
        for (int dx = 0; dx < COVER_SZ; dx++) {
            int sx = ox + dx * crop / COVER_SZ;
            const uint8_t *p = src + ((size_t)sy * sw + sx) * sc;
            uint8_t r = p[0], g = p[1], b = p[2], a = sc >= 4 ? p[3] : 255;
            dst[dy * COVER_SZ + dx] = r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
        }
    }
}
static void centre_crop_scale(const uint8_t *src, int sw, int sh, int sc) { centre_crop_scale_to(g_pixels, src, sw, sh, sc); }

static int ext_is(const char *p, const char *e) {
    size_t n = strlen(p), m = strlen(e);
    return n > m && !strcasecmp(p + n - m, e);
}

static uint32_t id3_syncsafe(const uint8_t *b) {
    return ((uint32_t)b[0] << 21) | ((uint32_t)b[1] << 14) |
           ((uint32_t)b[2] << 7)  | b[3];
}

static uint32_t be32(const uint8_t *b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  | b[3];
}

static int try_decode_image(const uint8_t *data, int len) {
    int w = 0, h = 0, c = 0;
    uint8_t *img = stbi_load_from_memory(data, len, &w, &h, &c, 0);
    if (!img || w < 4 || h < 4 || c < 3) { if (img) stbi_image_free(img); return 0; }
    centre_crop_scale(img, w, h, c);
    stbi_image_free(img);
    return 1;
}

static int load_id3_apic(int fd) {
    uint8_t hdr[10];
    if (read(fd, hdr, 10) != 10) return 0;
    if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3') return 0;

    int ver = hdr[3];
    uint32_t tag_size = id3_syncsafe(hdr + 6);
    if (tag_size < 10 || tag_size > 4 * 1024 * 1024) return 0;

    uint8_t *tag = malloc(tag_size);
    if (!tag) return 0;
    ssize_t n = read(fd, tag, tag_size);
    if (n != (ssize_t)tag_size) { free(tag); return 0; }

    uint32_t pos = 0;
    if (hdr[5] & 0x40) {
        if (pos + 4 > tag_size) { free(tag); return 0; }
        uint32_t ext_sz = (ver >= 4) ? id3_syncsafe(tag) : be32(tag);
        pos = (ver >= 4) ? ext_sz : ext_sz + 4;
    }

    while (pos + 10 <= tag_size) {
        const uint8_t *f = tag + pos;
        if (f[0] == 0) break;

        uint32_t fsz = (ver >= 4) ? id3_syncsafe(f + 4) : be32(f + 4);
        if (fsz == 0 || pos + 10 + fsz > tag_size) break;

        if (f[0] == 'A' && f[1] == 'P' && f[2] == 'I' && f[3] == 'C') {
            const uint8_t *d = f + 10;
            uint32_t dlen = fsz, off = 1;
            if (dlen < 4) goto next;

            while (off < dlen && d[off]) off++;
            if (off >= dlen) goto next;
            off++;
            if (off >= dlen) goto next;
            off++;

            uint8_t enc = d[0];
            if (enc == 0 || enc == 3) {
                while (off < dlen && d[off]) off++;
                if (off < dlen) off++;
            } else {
                while (off + 1 < dlen && !(d[off] == 0 && d[off + 1] == 0)) off += 2;
                if (off + 1 < dlen) off += 2;
            }

            if (off < dlen && try_decode_image(d + off, (int)(dlen - off))) {
                free(tag);
                return 1;
            }
        }
next:
        pos += 10 + fsz;
    }
    free(tag);
    return 0;
}

static int load_flac_picture(int fd) {
    uint8_t magic[4];
    if (read(fd, magic, 4) != 4) return 0;
    if (magic[0] != 'f' || magic[1] != 'L' || magic[2] != 'a' || magic[3] != 'C') return 0;

    for (;;) {
        uint8_t bh[4];
        if (read(fd, bh, 4) != 4) return 0;
        int last = bh[0] >> 7;
        int type = bh[0] & 0x7f;
        uint32_t blen = ((uint32_t)(bh[1]) << 16) | ((uint32_t)bh[2] << 8) | bh[3];
        if (blen > 8 * 1024 * 1024) return 0;

        if (type == 6) {
            uint8_t *blk = malloc(blen);
            if (!blk) return 0;
            if (read(fd, blk, blen) != (ssize_t)blen) { free(blk); return 0; }
            uint32_t p = 0;
            if (p + 4 > blen) { free(blk); return 0; }
            p += 4;
            if (p + 4 > blen) { free(blk); return 0; }
            uint32_t mime_len = be32(blk + p); p += 4;
            if (p + mime_len > blen) { free(blk); return 0; }
            p += mime_len;
            if (p + 4 > blen) { free(blk); return 0; }
            uint32_t desc_len = be32(blk + p); p += 4;
            if (p + desc_len > blen) { free(blk); return 0; }
            p += desc_len;
            p += 16;
            if (p + 4 > blen) { free(blk); return 0; }
            uint32_t pic_len = be32(blk + p); p += 4;
            if (p + pic_len > blen) { free(blk); return 0; }

            int ok = try_decode_image(blk + p, (int)pic_len);
            free(blk);
            if (ok) return 1;
        } else {
            if (lseek(fd, blen, SEEK_CUR) < 0) return 0;
        }
        if (last) break;
    }
    return 0;
}

static int cover_load_embedded(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int ok = 0;
    if (ext_is(path, ".mp3"))
        ok = load_id3_apic(fd);
    else if (ext_is(path, ".flac"))
        ok = load_flac_picture(fd);
    close(fd);
    return ok;
}

static const char *cover_names[] = {
    "cover.png", "cover.jpg", "cover.jpeg",
    "folder.png", "folder.jpg", "album.png", "album.jpg",
    "Cover.png", "Cover.jpg", "Folder.jpg", "Album.jpg",
    NULL
};

/* ---- remote covers (Jellyfin): fetched in a thread, so the menu and the audio never wait on the network ---- */
static void downscale_to(const uint32_t *src, int ssz, uint32_t *dst, int dsz);
static int (*g_remote_is)(const char *path);
static char *(*g_remote_get)(const char *path, int px, long *len);
static pthread_mutex_t g_rmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rcv = PTHREAD_COND_INITIALIZER;
#define NP THUMB_SLOTS                        /* queue slot of the now-playing cover; 0..THUMB_SLOTS-1 = thumbnails */
static char g_rpath[THUMB_SLOTS + 1][1024];   /* "" = nothing pending */
static unsigned g_rgen[THUMB_SLOTS + 1];      /* bumped when a pending or running fetch is no longer wanted */

static void *remote_thread(void *arg) {
    static uint32_t px[COVER_SZ * COVER_SZ];
    static char path[1024];
    for (;;) {
        pthread_mutex_lock(&g_rmx);
        int slot = -1;
        while (slot < 0) {
            for (int i = NP; i >= 0 && slot < 0; i--) if (g_rpath[i][0]) slot = i;   /* now playing first */
            if (slot < 0) pthread_cond_wait(&g_rcv, &g_rmx);
        }
        memcpy(path, g_rpath[slot], sizeof path);
        g_rpath[slot][0] = 0;
        unsigned gen = g_rgen[slot];
        pthread_mutex_unlock(&g_rmx);
        long len = 0;
        uint8_t *img = (uint8_t *)g_remote_get(path, COVER_SZ, &len);
        int w = 0, h = 0, c = 0;
        uint8_t *dec = img ? stbi_load_from_memory(img, (int)len, &w, &h, &c, 0) : NULL;
        int ok = dec && w >= 4 && h >= 4 && c >= 3;
        if (ok) centre_crop_scale_to(px, dec, w, h, c);
        if (dec) stbi_image_free(dec);
        free(img);
        pthread_mutex_lock(&g_rmx);
        if (ok && gen == g_rgen[slot]) {
            if (slot == NP) { memcpy(g_pixels, px, sizeof g_pixels); g_ready = 1; g_last_dir[0] = 0; }
            else { downscale_to(px, COVER_SZ, g_thumbs[slot], THUMB_SZ); g_thumb_ok[slot] = 1; }
        }
        pthread_mutex_unlock(&g_rmx);
    }
    return arg;
}

void cover_set_remote(int (*is_remote)(const char *path), char *(*get)(const char *path, int px, long *len)) {
    static pthread_t th;
    if (g_remote_get || !is_remote || !get) return;
    g_remote_is = is_remote;
    g_remote_get = get;
    if (pthread_create(&th, NULL, remote_thread, NULL)) g_remote_get = NULL;
}

static int remote_queue(int slot, const char *path) {
    if (!g_remote_get || !path || !g_remote_is(path)) return 0;
    pthread_mutex_lock(&g_rmx);
    snprintf(g_rpath[slot], sizeof g_rpath[slot], "%s", path);
    g_rgen[slot]++;
    pthread_cond_signal(&g_rcv);
    pthread_mutex_unlock(&g_rmx);
    return 1;
}

int cover_load_remote(const char *path) {
    if (!g_remote_get || !path || !g_remote_is(path)) return 0;
    pthread_mutex_lock(&g_rmx);
    memcpy(g_pixels, g_default_station_art, sizeof g_pixels);   /* until the fetch lands */
    g_ready = 1;
    g_last_dir[0] = 0;
    pthread_mutex_unlock(&g_rmx);
    return remote_queue(NP, path);
}

static void remote_cancel_np(void) {
    pthread_mutex_lock(&g_rmx);
    g_rpath[NP][0] = 0;
    g_rgen[NP]++;
    pthread_mutex_unlock(&g_rmx);
}

int cover_load_for_track(const char *track_path) {
    remote_cancel_np();
    if (!track_path) { g_ready = 0; return 0; }

    char dir[256];
    strncpy(dir, track_path, sizeof dir - 1); dir[sizeof dir - 1] = 0;
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0; else { g_ready = 0; return 0; }

    if (g_ready && !strcmp(dir, g_last_dir)) return 1;

    g_ready = 0;
    strncpy(g_last_dir, dir, sizeof g_last_dir - 1);

    if (cover_load_embedded(track_path)) { g_ready = 1; return 1; }

    for (const char **n = cover_names; *n; n++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, *n);
        int fsz = 0;
        uint8_t *fdata = load_file(path, &fsz);
        if (!fdata) continue;

        int w = 0, h = 0, c = 0;
        uint8_t *img = stbi_load_from_memory(fdata, fsz, &w, &h, &c, 0);
        free(fdata);
        if (!img || w < 4 || h < 4 || c < 3) { if (img) stbi_image_free(img); continue; }

        centre_crop_scale(img, w, h, c);
        stbi_image_free(img);
        g_ready = 1;
        return 1;
    }
    return 0;
}

static void sanitize_name(char *out, size_t n, const char *name) {
    size_t i = 0;
    while (*name && i < n - 1) {
        char c = *name++;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            c = '_';
        out[i++] = c;
    }
    out[i] = 0;
}

int cover_load_for_station(const char *station_name) {
    remote_cancel_np();
    if (!station_name || !station_name[0]) {
        memcpy(g_pixels, g_default_station_art, sizeof g_pixels);
        g_ready = 1;
        g_last_dir[0] = 0;
        return 1;
    }

    char safe[128];
    sanitize_name(safe, sizeof safe, station_name);

    static const char *exts[] = { ".png", ".jpg", ".jpeg", NULL };
    for (const char **ext = exts; *ext; ext++) {
        char path[512];
        snprintf(path, sizeof path, "/data/gta6-fm/icons/%s%s", safe, *ext);
        int fsz = 0;
        uint8_t *fdata = load_file(path, &fsz);
        if (!fdata) continue;

        int w = 0, h = 0, c = 0;
        uint8_t *img = stbi_load_from_memory(fdata, fsz, &w, &h, &c, 0);
        free(fdata);
        if (!img || w < 4 || h < 4 || c < 3) { if (img) stbi_image_free(img); continue; }

        centre_crop_scale(img, w, h, c);
        stbi_image_free(img);
        g_ready = 1;
        g_last_dir[0] = 0;
        return 1;
    }

    memcpy(g_pixels, g_default_station_art, sizeof g_pixels);
    g_ready = 1;
    g_last_dir[0] = 0;
    return 1;
}

static int try_cover_name(const char *name) {
    char safe[256];
    sanitize_name(safe, sizeof safe, name);
    static const char *exts[] = { ".jpg", ".png", ".jpeg", NULL };
    for (const char **ext = exts; *ext; ext++) {
        char path[512];
        snprintf(path, sizeof path, "/data/gta6-fm/covers/%s%s", safe, *ext);
        int fsz = 0;
        uint8_t *fdata = load_file(path, &fsz);
        if (!fdata) continue;
        int w = 0, h = 0, c = 0;
        uint8_t *img = stbi_load_from_memory(fdata, fsz, &w, &h, &c, 0);
        free(fdata);
        if (!img || w < 4 || h < 4 || c < 3) { if (img) stbi_image_free(img); continue; }
        centre_crop_scale(img, w, h, c);
        stbi_image_free(img);
        return 1;
    }
    return 0;
}

int cover_load_for_track_name(const char *artist, const char *title) {
    if (!title || !title[0]) return 0;

    char buf[256];
    if (artist && artist[0]) {
        snprintf(buf, sizeof buf, "%s - %s", artist, title);
        if (try_cover_name(buf)) { g_ready = 1; g_last_dir[0] = 0; return 1; }
    }
    if (try_cover_name(title)) { g_ready = 1; g_last_dir[0] = 0; return 1; }
    return 0;
}

void cover_request_fetch(void) {
    int fd = open("/data/gta6-fm/fetch_request.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        const char *msg = "fetch\n";
        write(fd, msg, strlen(msg));
        close(fd);
    }
}

static void downscale_to(const uint32_t *src, int ssz, uint32_t *dst, int dsz) {
    for (int y = 0; y < dsz; y++)
        for (int x = 0; x < dsz; x++) {
            int sx = x * ssz / dsz, sy = y * ssz / dsz;
            if (sx >= ssz) sx = ssz - 1;
            if (sy >= ssz) sy = ssz - 1;
            dst[y * dsz + x] = src[sy * ssz + sx];
        }
}

int cover_load_thumb(int slot, const char *path, const char *artist, const char *title) {
    if (slot < 0 || slot >= THUMB_SLOTS) return 0;
    g_thumb_ok[slot] = 0;
    if (remote_queue(slot, path)) return 0;

    pthread_mutex_lock(&g_rmx);
    uint32_t saved[COVER_SZ * COVER_SZ];
    int saved_ready = g_ready;
    char saved_dir[256];
    memcpy(saved, g_pixels, sizeof saved);
    memcpy(saved_dir, g_last_dir, sizeof saved_dir);

    g_ready = 0;
    g_last_dir[0] = 0;
    int ok = 0;

    if (!ok && artist && artist[0] && title && title[0]) {
        char buf[256];
        snprintf(buf, sizeof buf, "%s - %s", artist, title);
        ok = try_cover_name(buf);
    }
    if (!ok && title && title[0])
        ok = try_cover_name(title);

    if (!ok && path && path[0])
        ok = cover_load_embedded(path);

    if (!ok && path && path[0]) {
        char dir[256];
        strncpy(dir, path, sizeof dir - 1); dir[sizeof dir - 1] = 0;
        char *sl = strrchr(dir, '/');
        if (sl) {
            *sl = 0;
            for (const char **n = cover_names; *n && !ok; n++) {
                char cp[512];
                snprintf(cp, sizeof cp, "%s/%s", dir, *n);
                int fsz = 0;
                uint8_t *fdata = load_file(cp, &fsz);
                if (!fdata) continue;
                int w = 0, h = 0, c = 0;
                uint8_t *img = stbi_load_from_memory(fdata, fsz, &w, &h, &c, 0);
                free(fdata);
                if (!img || w < 4 || h < 4 || c < 3) { if (img) stbi_image_free(img); continue; }
                centre_crop_scale(img, w, h, c);
                stbi_image_free(img);
                ok = 1;
            }
        }
    }

    if (ok)
        downscale_to(g_pixels, COVER_SZ, g_thumbs[slot], THUMB_SZ);
    g_thumb_ok[slot] = ok;

    memcpy(g_pixels, saved, sizeof saved);
    memcpy(g_last_dir, saved_dir, sizeof saved_dir);
    g_ready = saved_ready;
    pthread_mutex_unlock(&g_rmx);
    return ok;
}

void cover_clear_thumbs(void) {
    pthread_mutex_lock(&g_rmx);
    for (int i = 0; i < THUMB_SLOTS; i++) { g_thumb_ok[i] = 0; g_rpath[i][0] = 0; g_rgen[i]++; }
    pthread_mutex_unlock(&g_rmx);
}

int cover_thumb_ready(int slot) {
    return slot >= 0 && slot < THUMB_SLOTS && g_thumb_ok[slot];
}

const uint32_t *cover_thumb_pixels(int slot) {
    if (slot < 0 || slot >= THUMB_SLOTS || !g_thumb_ok[slot]) return NULL;
    return g_thumbs[slot];
}

int cover_thumb_sz(void) { return THUMB_SZ; }
