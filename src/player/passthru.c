// Radio passthrough. The game decodes each radio station's song into a stream decoder whose PCM ring
// (30,720 bytes = 160 ms of 48 kHz stereo int16) is committed in 40/80 ms chunks and played >= 64 ms later.
// This thread follows the chain
//   radio [+0xF68] station -> pairs (+0xA20 owner / +0xA28 record, i < 8) whose owner is one of the
//   station's track objects (station +0x20..+0x38) -> record +0x48 streaming slot -> stream player
//   (pool [0xE133F80], +0x68 == slot index) -> decoder (+0x60) -> ring (+0x100) + header (+0x138)
// and, every time the target station's decoder commits n new bytes, overwrites them with n bytes from our
// queue (or silence on underrun). The game does everything else: emitter position, muffling, volume, fades,
// and the car keeps "playing" when left running. Only PCM bytes inside the ring are written, never code.
// Target: the station the radio is tuned to; after getting out, the last tuned station (the parked car).
// Other mono streams of the target (DJ / link speech) are overwritten with silence.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "passthru.h"

#define OBJ_VA     0xE0EC6C0ull       // 0x400000 + 0xDCEC6C0: radio object pointer
#define SLOTS_VA   0xE179E00ull
#define POOL_VA    0xE133F80ull
#define PLAYER_VT  0xA795598ull
#define RING       30720u
#define QCAP       (48000 * 2)        // 2 s queue, frames

static pid_t g_pid;
static void (*g_log)(const char *fmt, ...);
static int16_t g_q[QCAP * 2];
static atomic_long g_rd, g_wr;        // frames, monotonic
static atomic_int g_flush, g_paused, g_active;
static _Atomic uint64_t g_only;
static long g_fed, g_under, g_commits;   // frames fed / frames of silence on underrun / chunks replaced

static int rd(uint64_t a, void *v, size_t n) { return kernel_proc_copyout(g_pid, (intptr_t)a, v, n); }
static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
static uint32_t rdw(uint64_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }

void pt_push(const int16_t *pcm, int frames) {
    long w = atomic_load(&g_wr);
    for (int i = 0; i < frames; i++) {
        long k = (w + i) % QCAP;
        g_q[2 * k] = pcm[2 * i]; g_q[2 * k + 1] = pcm[2 * i + 1];
    }
    atomic_store(&g_wr, w + frames);
}
long pt_buffered(void) { return atomic_load(&g_wr) - atomic_load(&g_rd); }
void pt_flush(void) { atomic_store(&g_flush, 1); }
void pt_pause(int on) { atomic_store(&g_paused, on); }
int pt_active(void) { return atomic_load(&g_active); }
void pt_only(uint64_t st) { atomic_store(&g_only, st); }

// fill out[0..n) bytes from the queue (silence past what's queued)
static void pop(uint8_t *out, uint32_t n) {
    if (atomic_exchange(&g_flush, 0)) atomic_store(&g_rd, atomic_load(&g_wr));
    long r = atomic_load(&g_rd), have = atomic_load(&g_wr) - r, fr = n / 4;
    g_fed += fr < have ? fr : have; g_under += fr > have ? fr - have : 0;
    int16_t *o = (int16_t *)out;
    for (long i = 0; i < fr; i++) {
        if (i < have) { long k = (r + i) % QCAP; o[2 * i] = g_q[2 * k]; o[2 * i + 1] = g_q[2 * k + 1]; }
        else o[2 * i] = o[2 * i + 1] = 0;
    }
    atomic_store(&g_rd, r + (fr < have ? fr : have));
}

struct tgt { uint64_t key[3], d, pl, hdr, ring; uint32_t lw, size; int16_t sidx; uint8_t ch; };
static struct tgt T[8];
static uint8_t g_pool[4096 * 0x300];

static void resolve(uint64_t robj, int i, int *scanned) {
    struct tgt *g = &T[i];
    uint64_t own = rq(robj + 0xA20 + 0x10ull * i), rec = rq(robj + 0xA28 + 0x10ull * i);
    uint64_t slot = own && rec ? rq(rec + 0x48) : 0;
    if (g->ring && own == g->key[0] && rec == g->key[1] && slot == g->key[2]) return;
    memset(g, 0, sizeof *g);
    if (!slot) return;
    uint64_t slots = rq(SLOTS_VA), base = rq(POOL_VA);
    uint32_t cnt = rdw(POOL_VA + 8), stride = rdw(POOL_VA + 0xC);
    if (slot < slots || stride < 0x80 || stride > 0x300 || cnt > 4096) return;
    long sidx = (long)((slot - slots) / 0x870);
    if (!*scanned) { rd(base, g_pool, (size_t)cnt * stride); *scanned = 1; }
    for (uint32_t k = 0; k < cnt; k++) {
        uint8_t *p = g_pool + (size_t)k * stride;
        uint64_t vt; int16_t s16; uint16_t ch;
        memcpy(&vt, p, 8); memcpy(&s16, p + 0x68, 2); memcpy(&ch, p + 0x78, 2);
        if (vt != PLAYER_VT || s16 != sidx || (ch != 1 && ch != 2)) continue;
        uint64_t pl = base + (uint64_t)k * stride, d = rq(pl + 0x60);
        uint32_t size = d ? rdw(d + 0x10c) : 0;
        if (!d || !rdw(d + 0x134) || size != RING / (3 - ch)) return;
        uint64_t h = rq(d + 0x138), r = rq(d + 0x100);
        if (r < d || r > d + 0x400 || rdw(h + 0xc) != 0) return;
        g->key[0] = own; g->key[1] = rec; g->key[2] = slot;
        g->d = d; g->pl = pl; g->hdr = h; g->ring = r; g->size = size; g->sidx = (int16_t)sidx; g->ch = (uint8_t)ch;
        g->lw = rdw(h + 4);
        return;
    }
}

static int owned_by(uint64_t st, uint64_t own) {
    if (!st || !own) return 0;
    for (int m = 0; m < 4; m++) if (rq(st + 0x20 + 8ull * m) == own) return 1;
    return 0;
}

static void *thread(void *arg) {
    static uint8_t buf[RING];
    uint64_t last_res = 0, station = 0, last_hb = now_ns();
    int primary = -1;
    for (;;) {
        uint64_t t = now_ns();
        if (t - last_res > 100000000ull) {                       // 10x a second: follow the chain
            last_res = t;
            uint64_t robj = rq(OBJ_VA);
            int scanned = 0;
            if (robj) {
                uint8_t on = 0; rd(robj + 0x1008, &on, 1);
                uint64_t cur = rq(robj + 0xF68);
                uint64_t only = atomic_load(&g_only);
                if (only && on && cur && cur != only) station = 0;   // tuned to another station (cur 0 = leaving the car: keep it)
                if (on && cur && cur != station && (!only || cur == only)) { station = cur; if (g_log) g_log("passthru: station 0x%lx", (unsigned long)cur); }
                for (int i = 0; i < 8; i++) resolve(robj, i, &scanned);
                // primary = a stereo pair of the target station; keep the current one while it lasts
                // else a mono one (out of the car the parked car plays the station as a mono 3D sound): music mixed down
                if (primary < 0 || !T[primary].ring || T[primary].ch != 2 || !owned_by(station, T[primary].key[0])) {
                    int np = -1, mono = -1;
                    for (int i = 0; i < 8 && np < 0; i++)
                        if (T[i].ring && owned_by(station, T[i].key[0])) { if (T[i].ch == 2) np = i; else if (mono < 0) mono = i; }
                    if (np < 0) {
                        if (primary >= 0 && T[primary].ring && T[primary].ch == 1 && owned_by(station, T[primary].key[0])) np = primary;
                        else np = mono;
                    }
                    if (np != primary && g_log) g_log("passthru: stream %d (slot %d, %s)", np, np >= 0 ? T[np].sidx : -1,
                                                      np < 0 ? "none" : T[np].ch == 2 ? "stereo" : "mono");
                    primary = np;
                }
            } else primary = -1;
            atomic_store(&g_active, primary >= 0);
        }
        if (t - last_hb > 30000000000ull && g_log) {
            last_hb = t;
            g_log("passthru: stream %d, %ld chunks, fed %.1f s, silence %.1f s, queued %.2f s%s", primary, g_commits,
                  g_fed / 48000.0, g_under / 48000.0, pt_buffered() / 48000.0, atomic_load(&g_paused) ? ", paused" : "");
        }
        for (int i = 0; i < 8; i++) {
            struct tgt *g = &T[i];
            if (!g->ring) continue;
            uint32_t w = rdw(g->hdr + 4);
            if (w >= g->size) { g->ring = 0; continue; }
            if (w == g->lw) continue;
            uint32_t n = (w + g->size - g->lw) % g->size;
            int mine = i == primary || (g->ch == 1 && owned_by(station, g->key[0]));
            if (mine && !atomic_load(&g_paused) && n && n <= g->size / 2 && !(n & 3)) {
                int16_t ps = -1; rd(g->pl + 0x68, &ps, 2);
                if (rq(g->pl + 0x60) == g->d && rq(g->d + 0x138) == g->hdr && rdw(g->d + 0x10c) == g->size && ps == g->sidx) {
                    if (i == primary && g->ch == 2) { pop(buf, n); g_commits++; }
                    else if (i == primary) {                        // mono ring: n bytes = n/2 frames, from 2n bytes of stereo
                        static int16_t st2[RING];
                        pop((uint8_t *)st2, 2 * n); g_commits++;
                        int16_t *o = (int16_t *)buf;
                        for (uint32_t k = 0; k < n / 2; k++) o[k] = (int16_t)(((int32_t)st2[2 * k] + st2[2 * k + 1]) / 2);
                    } else memset(buf, 0, n);
                    uint32_t a = n < g->size - g->lw ? n : g->size - g->lw;
                    kernel_proc_copyin(g_pid, buf, (intptr_t)(g->ring + g->lw), a);
                    if (n > a) kernel_proc_copyin(g_pid, buf + a, (intptr_t)g->ring, n - a);
                }
            }
            g->lw = w;
        }
        usleep(1000);
    }
    return arg;
}

int pt_start(pid_t pid, void (*log)(const char *fmt, ...)) {
    g_pid = pid; g_log = log;
    pthread_t th;
    return pthread_create(&th, NULL, thread, NULL);
}
