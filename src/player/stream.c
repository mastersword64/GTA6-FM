// VI-Patch radio: internet radio stream support (HTTP / Icecast / Shoutcast MP3 streams).
// A recv thread fills a ring buffer (stripping ICY metadata); dr_mp3's read callback consumes it.
// HTTP only — no TLS. Put direct stream URLs in /data/vi-patch/radio/stations.txt.
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../third_party/dr_mp3.h"
#include "stream.h"

#define RBUF_SIZE   (128 * 1024)
#define HDR_MAX     4096
#define RECV_CHUNK  4096
#define PREBUF      4096

struct vr_stream {
    int sock;
    drmp3 mp3;
    unsigned ch;
    int icy_metaint;
    int icy_count;
    uint8_t rbuf[RBUF_SIZE];
    int rhead, rtail;
    pthread_mutex_t rmx;
    pthread_cond_t  rcv;
    pthread_t thr;
    volatile int alive;
    volatile int started;
    char title[256];
};

// ---- ring buffer (caller holds rmx) ----

static int rb_avail(vr_stream *s) {
    return (s->rhead - s->rtail + RBUF_SIZE) % RBUF_SIZE;
}

static int rb_space(vr_stream *s) {
    return RBUF_SIZE - 1 - rb_avail(s);
}

static void rb_write(vr_stream *s, const uint8_t *data, int n) {
    for (int i = 0; i < n; i++) {
        s->rbuf[s->rhead] = data[i];
        s->rhead = (s->rhead + 1) % RBUF_SIZE;
    }
}

static int rb_read_locked(vr_stream *s, uint8_t *out, int n) {
    int have = rb_avail(s);
    if (n > have) n = have;
    for (int i = 0; i < n; i++) {
        out[i] = s->rbuf[s->rtail];
        s->rtail = (s->rtail + 1) % RBUF_SIZE;
    }
    return n;
}

// ---- URL parsing ----

static int parse_url(const char *url, char *host, int hsz, int *port, char *path, int psz) {
    if (strncmp(url, "http://", 7)) return -1;
    const char *h = url + 7;
    const char *slash = strchr(h, '/');
    const char *colon = strchr(h, ':');
    if (colon && (!slash || colon < slash)) {
        int hl = (int)(colon - h);
        if (hl <= 0 || hl >= hsz) return -1;
        memcpy(host, h, hl); host[hl] = 0;
        *port = atoi(colon + 1);
    } else {
        int hl = slash ? (int)(slash - h) : (int)strlen(h);
        if (hl <= 0 || hl >= hsz) return -1;
        memcpy(host, h, hl); host[hl] = 0;
        *port = 80;
    }
    snprintf(path, psz, "%s", slash ? slash : "/");
    return 0;
}

// ---- raw DNS resolver (UDP to 8.8.8.8:53, no sceNet/getaddrinfo) ----

static uint32_t dns_resolve(const char *host) {
    uint8_t pkt[512];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0xAB; pkt[1] = 0xCD;
    pkt[2] = 0x01; pkt[3] = 0x00;
    pkt[4] = 0x00; pkt[5] = 0x01;

    int off = 12;
    const char *p = host;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        if (off + 1 + len > 500) return INADDR_NONE;
        pkt[off++] = (uint8_t)len;
        memcpy(pkt + off, p, len);
        off += len;
        p += len + (dot ? 1 : 0);
    }
    pkt[off++] = 0;
    pkt[off++] = 0; pkt[off++] = 1;
    pkt[off++] = 0; pkt[off++] = 1;

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return INADDR_NONE;
    struct timeval tv = { .tv_sec = 3 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    struct sockaddr_in dns;
    memset(&dns, 0, sizeof dns);
    dns.sin_family = AF_INET;
    dns.sin_port = htons(53);
    dns.sin_addr.s_addr = inet_addr("8.8.8.8");

    sendto(s, pkt, off, 0, (struct sockaddr *)&dns, sizeof dns);

    uint8_t resp[512];
    ssize_t n = recv(s, resp, sizeof resp, 0);
    close(s);
    if (n < 12) return INADDR_NONE;

    int ancount = (resp[6] << 8) | resp[7];
    if (ancount == 0) return INADDR_NONE;

    int pos = 12;
    while (pos < n && resp[pos]) {
        if ((resp[pos] & 0xC0) == 0xC0) { pos += 2; break; }
        pos += 1 + resp[pos];
    }
    if (pos < n && resp[pos] == 0) pos++;
    pos += 4;

    for (int i = 0; i < ancount && pos + 10 < n; i++) {
        if ((resp[pos] & 0xC0) == 0xC0) pos += 2;
        else { while (pos < n && resp[pos]) pos += 1 + resp[pos]; pos++; }
        int rtype = (resp[pos] << 8) | resp[pos + 1];
        int rdlen = (resp[pos + 8] << 8) | resp[pos + 9];
        pos += 10;
        if (rtype == 1 && rdlen == 4 && pos + 4 <= n) {
            uint32_t ip;
            memcpy(&ip, resp + pos, 4);
            return ip;
        }
        pos += rdlen;
    }
    return INADDR_NONE;
}

// ---- TCP connect (raw DNS + inet_addr fallback) ----

static int tcp_connect(const char *host, int port) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = inet_addr(host);
    if (sa.sin_addr.s_addr == INADDR_NONE)
        sa.sin_addr.s_addr = dns_resolve(host);
    if (sa.sin_addr.s_addr == INADDR_NONE) return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval ct = { .tv_sec = 5 };
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &ct, sizeof ct);
    if (connect(s, (struct sockaddr *)&sa, sizeof sa)) { close(s); return -1; }
    return s;
}

// ---- blocking recv of exactly n bytes ----

static int recv_exact(int sock, void *buf, int n) {
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = recv(sock, p, n, 0);
        if (r <= 0) return -1;
        p += (int)r; n -= (int)r;
    }
    return 0;
}

// ---- HTTP request + response header parsing ----

static int http_handshake(int sock, const char *host, const char *path,
                          int *metaint, char *station, int ssz) {
    char req[1024];
    int n = snprintf(req, sizeof req,
        "GET %s HTTP/1.0\r\n"
        "Host: %s\r\n"
        "User-Agent: VI-Patch/1.0\r\n"
        "Icy-MetaData: 1\r\n"
        "Accept: */*\r\n"
        "Connection: close\r\n"
        "\r\n", path, host);
    if (send(sock, req, n, 0) != n) return -1;

    char hdr[HDR_MAX];
    int hn = 0;
    *metaint = 0;
    station[0] = 0;
    while (hn < HDR_MAX - 1) {
        ssize_t r = recv(sock, hdr + hn, 1, 0);
        if (r <= 0) return -1;
        hn++;
        if (hn >= 4 && !memcmp(hdr + hn - 4, "\r\n\r\n", 4)) break;
    }
    hdr[hn] = 0;

    if (strncmp(hdr, "ICY 200", 7) && strncmp(hdr, "HTTP/1.0 200", 12) &&
        strncmp(hdr, "HTTP/1.1 200", 12))
        return -1;

    for (char *line = strchr(hdr, '\n'); line && *++line && *line != '\r';
         line = strchr(line, '\n')) {
        if (!strncasecmp(line, "icy-metaint:", 12))
            *metaint = atoi(line + 12);
        else if (!strncasecmp(line, "icy-name:", 9)) {
            const char *v = line + 9;
            while (*v == ' ') v++;
            const char *end = strpbrk(v, "\r\n");
            int len = end ? (int)(end - v) : (int)strlen(v);
            if (len >= ssz) len = ssz - 1;
            memcpy(station, v, len); station[len] = 0;
        }
    }
    return 0;
}

// ---- ICY metadata -> title ----

static void parse_icy_meta(vr_stream *s, const uint8_t *meta, int len) {
    (void)len;
    const char *st = strstr((const char *)meta, "StreamTitle='");
    if (!st) return;
    st += 13;
    const char *end = strchr(st, '\'');
    if (!end || end <= st) return;
    int tl = (int)(end - st);
    if (tl >= (int)sizeof s->title) tl = (int)sizeof s->title - 1;
    memcpy(s->title, st, tl);
    s->title[tl] = 0;
}

// ---- recv thread ----

static void *recv_thread(void *arg) {
    vr_stream *s = arg;
    uint8_t tmp[RECV_CHUNK];

    while (s->alive) {
        int chunk = RECV_CHUNK;

        if (s->icy_metaint > 0) {
            int remain = s->icy_metaint - s->icy_count;
            if (remain <= 0) {
                uint8_t mlen;
                if (recv_exact(s->sock, &mlen, 1)) { s->alive = 0; break; }
                if (mlen > 0) {
                    int ml = (int)mlen * 16;
                    uint8_t mb[4080 + 1];
                    if (ml > (int)sizeof mb - 1) ml = (int)sizeof mb - 1;
                    if (recv_exact(s->sock, mb, ml)) { s->alive = 0; break; }
                    mb[ml] = 0;
                    parse_icy_meta(s, mb, ml);
                }
                s->icy_count = 0;
                remain = s->icy_metaint;
            }
            if (chunk > remain) chunk = remain;
        }

        pthread_mutex_lock(&s->rmx);
        while (rb_space(s) < chunk && s->alive) {
            pthread_mutex_unlock(&s->rmx);
            usleep(10000);
            pthread_mutex_lock(&s->rmx);
        }
        pthread_mutex_unlock(&s->rmx);
        if (!s->alive) break;

        ssize_t r = recv(s->sock, tmp, chunk, 0);
        if (r <= 0) { s->alive = 0; break; }
        if (s->icy_metaint > 0) s->icy_count += (int)r;

        pthread_mutex_lock(&s->rmx);
        rb_write(s, tmp, (int)r);
        pthread_cond_signal(&s->rcv);
        pthread_mutex_unlock(&s->rmx);
    }

    pthread_mutex_lock(&s->rmx);
    pthread_cond_signal(&s->rcv);
    pthread_mutex_unlock(&s->rmx);
    s->started = 0;
    return NULL;
}

// ---- dr_mp3 callbacks ----

static size_t mp3_read_cb(void *ud, void *out, size_t bytes) {
    vr_stream *s = ud;
    size_t total = 0;
    uint8_t *p = out;
    while (total < bytes) {
        pthread_mutex_lock(&s->rmx);
        while (rb_avail(s) == 0 && s->alive) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 5;
            if (pthread_cond_timedwait(&s->rcv, &s->rmx, &ts) != 0) {
                pthread_mutex_unlock(&s->rmx);
                return total;
            }
        }
        int n = rb_read_locked(s, p + total, (int)(bytes - total));
        pthread_mutex_unlock(&s->rmx);
        if (n <= 0 && !s->alive) break;
        total += (size_t)n;
    }
    return total;
}

// seek and tell are NULL — dr_mp3 skips trailing-tag scanning for non-seekable streams

// ---- plain GET of a whole response (used for the Jellyfin API) ----

char *vr_http_get_n(const char *url, const char *extra_hdr, int *status, long max_bytes, long *out_len) {
    char host[256], path[1024];
    if (out_len) *out_len = 0;
    int port;
    *status = 0;
    if (parse_url(url, host, sizeof host, &port, path, sizeof path)) return NULL;
    int sock = tcp_connect(host, port);
    if (sock < 0) return NULL;
    struct timeval tv = { .tv_sec = 15 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char req[2048];
    int n = snprintf(req, sizeof req,
        "GET %s HTTP/1.0\r\n"
        "Host: %s:%d\r\n"
        "User-Agent: GTA6-FM/2.0\r\n"
        "Accept: application/json\r\n"
        "%s"
        "Connection: close\r\n"
        "\r\n", path, host, port, extra_hdr ? extra_hdr : "");
    if (n >= (int)sizeof req || send(sock, req, n, 0) != n) { close(sock); return NULL; }
    long cap = 64 * 1024, len = 0;
    char *buf = malloc(cap + 1);
    while (buf) {
        if (len == cap) {
            if (cap >= max_bytes) break;
            cap *= 2;
            char *nb = realloc(buf, cap + 1);
            if (!nb) { free(buf); buf = NULL; break; }
            buf = nb;
        }
        ssize_t r = recv(sock, buf + len, cap - len, 0);
        if (r <= 0) break;
        len += r;
    }
    close(sock);
    if (!buf) return NULL;
    buf[len] = 0;
    if (!strncmp(buf, "HTTP/1.", 7) && len > 12) *status = atoi(buf + 9);
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) { free(buf); return NULL; }
    body += 4;
    long blen = len - (long)(body - buf);
    memmove(buf, body, blen + 1);
    if (out_len) *out_len = blen;
    return buf;
}
char *vr_http_get(const char *url, const char *extra_hdr, int *status, long max_bytes) {
    return vr_http_get_n(url, extra_hdr, status, max_bytes, NULL);
}

// ---- public API ----

int vr_is_stream(const char *path) {
    return path && !strncmp(path, "http://", 7);
}

vr_stream *vr_stream_open(const char *url, unsigned *rate, unsigned *ch,
                           char *title_out, size_t title_sz) {
    char host[256], path[512];
    int port;
    if (parse_url(url, host, sizeof host, &port, path, sizeof path))
        return NULL;

    int sock = tcp_connect(host, port);
    if (sock < 0) return NULL;

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    int metaint;
    char station[256];
    if (http_handshake(sock, host, path, &metaint, station, sizeof station)) {
        close(sock); return NULL;
    }

    tv.tv_sec = 10;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    vr_stream *s = calloc(1, sizeof *s);
    if (!s) { close(sock); return NULL; }

    s->sock = sock;
    s->icy_metaint = metaint;
    s->alive = 1;
    pthread_mutex_init(&s->rmx, NULL);
    pthread_cond_init(&s->rcv, NULL);

    snprintf(s->title, sizeof s->title, "%s", station);

    if (title_out && title_sz)
        snprintf(title_out, title_sz, "%s", s->title);

    s->started = 1;
    pthread_create(&s->thr, NULL, recv_thread, s);

    for (int i = 0; i < 200 && s->alive; i++) {
        pthread_mutex_lock(&s->rmx);
        int have = rb_avail(s);
        pthread_mutex_unlock(&s->rmx);
        if (have >= PREBUF) break;
        usleep(50000);
    }

    if (!drmp3_init(&s->mp3, mp3_read_cb, NULL, NULL, NULL, s, NULL)) {
        s->alive = 0;
        pthread_mutex_lock(&s->rmx);
        pthread_cond_signal(&s->rcv);
        pthread_mutex_unlock(&s->rmx);
        pthread_join(s->thr, NULL);
        close(sock);
        pthread_mutex_destroy(&s->rmx);
        pthread_cond_destroy(&s->rcv);
        free(s);
        return NULL;
    }

    *rate = s->mp3.sampleRate;
    *ch = s->mp3.channels;
    s->ch = s->mp3.channels;
    return s;
}

long vr_stream_read(vr_stream *s, int16_t *buf, long frames) {
    return (long)drmp3_read_pcm_frames_s16(&s->mp3, (drmp3_uint64)frames, buf);
}

const char *vr_stream_title(vr_stream *s) {
    return s->title;
}

int vr_stream_alive(vr_stream *s) {
    return s->alive;
}

void vr_stream_close(vr_stream *s) {
    if (!s) return;
    s->alive = 0;
    pthread_mutex_lock(&s->rmx);
    pthread_cond_signal(&s->rcv);
    pthread_mutex_unlock(&s->rmx);
    if (s->started) pthread_join(s->thr, NULL);
    drmp3_uninit(&s->mp3);
    close(s->sock);
    pthread_mutex_destroy(&s->rmx);
    pthread_cond_destroy(&s->rcv);
    free(s);
}
