// GTA VI game integration for GTA6-FM: vehicle detection, radio wheel injection,
// silent cave, radio-off cave, name capture, now-playing in wheel, L3+Dpad combos,
// radio list re-add.  Ported from VI-Patch radiocustom.c + vi_radio.c + vipatch.c
// (PPSA38500 v01.002.001 / v01.002.002).
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <netinet/in.h>
#include <ps5/kernel.h>
#include "game.h"
#include "gpu_overlay.h"
#include "fm_bridge.h"
#include "offcave.h"
#include "skipcave.h"

#define TITLE       "PPSA38500"
#define PAGE_RVA    0xE7C6000u
#define PAGE_RVA_ALT 0xE7C3000u   // alternate clone location when MVFG occupies PAGE_RVA
#define MVFG_MAGIC  0x6765526d46355350ull  // "PS5FmReg" — MVFG reg_shared signature
#define ST_SIZE     0x670u
#define AS_OFF      0x700u
#define AS_MAX      0x400u
#define OBJ_RVA     0xDCEC6C0u
#define O_TAB       0x8u
#define O_TAB_CNT   0x10u
#define O_LIST      0x40u
#define O_COUNT     0x840u
#define O_WHEEL     0x964u
#define O_CHANGE    0x978u
#define O_CUR       0xF68u
#define O_VEH       0xF98u
#define O_RADIO_ON  0x1008u
#define ST_ASSET    0x368u
#define O_MAPN      0xFA8u
#define O_MAPB      0xFB0u
#define E_ST        0x1C0u
#define E_REQ       0x200u
#define E_ON        0x3D7u
#define RC_HASH     0xF60CF1EAu

// ECS vehicle detection
#define RVA_PED      0xDCDBCB0u
#define RVA_ECS_STR  0xDCECE4Cu
#define RVA_ECS_WRD  0xDCECE58u
#define RVA_ECS_TBL  0xDCECE68u
#define ECS_SLOT_VEH 0x47
#define VEH_FLAG_IN  0x20

// Cave addresses
#define SITE        0x840F896u
#define CAVE_OFF    0x8F6B700u
#define S_SITE      0x669FC2Au
#define S_CAVE      0x8F6B780u
#define REQP        0xE7C6F00u
#define REQV        0xE7C6F08u
#define S_ON        0xE7C6F20u

// Name capture cave
#define CAP_CAVE    0x8F6B600u
#define CAP_RES     0xE7C7180u
#define CAP_SITE    0x1F6B340u
static const char CAP_HEX[] = "81fe864409fd7405e9730200004883ec08e8900000004883c408ff0568bb850548890559bb85054885c07479515231c9488b140850488d0554bb8505488914085883c10883f93072e7488b1031c950488b040a52488d1565bb85054889040a5a5883c10883f94072e5488d0db0c64401483908752e488b50084885d2742531c9803c0a00741dffc183f90772f3c7024375737466c742046f6dc6420600ff05e9ba85055a59c3554889e541574156e995fcfff8";
static const uint8_t CAP_SITE_PAY[8] = { 0xe9, 0x3b, 0x05, 0x00, 0x07, 0x90, 0x90, 0x90 };

// L3 + D-pad combos
#define PAD0_HELD   0xE063660u

static const uint8_t SITE_ORIG[7] = { 0x48, 0x8b, 0x3d, 0xb3, 0x54, 0xc5, 0x05 };
static const uint8_t S_ORIG[8]    = { 0x4c, 0x89, 0xff, 0xe8, 0x4e, 0x92, 0x03, 0xfa };

static game_log_fn L;
static pid_t g_pid = -1;
static uint64_t g_base;
static uint64_t g_clone;
static uint64_t g_obj;
static uint64_t g_dmap, g_cr3;
static int g_caves_installed;
static int g_offcave_installed;
static int g_cap_installed;
static uint64_t g_cap_tobj;
static uint8_t g_cap_site_bak[8];
static int g_cap_standalone;
static uint32_t g_cap_cave_rva;
static uint32_t g_cap_res_rva;
static uint32_t g_pad_last;

int sceKernelGetAppInfo(int pid, void *info);

static void game_ui_entry(void);
static void game_cap_install(void);
static void pad_dmap_resolve(void);
static void game_cap_poll(void);

// Coexistence: detected state of other payloads
static int g_vipatch_detected;    // 1 = VI-Patch is running
static int g_mvfg_detected;       // 1 = MVFG is running (owns BSS 0xE7C6000+ and caves)
static int g_ext_custom;          // 1 = Custom station was added by another payload
static int g_ext_caves;           // 1 = caves already installed by another payload

// MVFG pad masking: write menu_open to MVFG's mh_state so it zeros game input
#define MH_STATE_ADDR 0xEBC7000ULL
#define MH_MAGIC      0x38304C4F4E454D4DULL
#define MH_PAD_GOT_VA (0x400000ULL + 0xa3ea780ULL)
static int g_mh_menu_off;  // offset of menu_open in mh_state (0 = not found)

// ---- kernel call serialization (exploit path is not thread-safe) ----
static volatile int g_kern_lock;
static inline void kern_lock(void)   { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
static inline void kern_unlock(void) { __sync_lock_release(&g_kern_lock); }

// ---- helpers ----

static int rd(uint64_t a, void *v, size_t n) { kern_lock(); int r = kernel_proc_copyout(g_pid, (intptr_t)a, v, n); kern_unlock(); return r; }
static int wr(uint64_t a, const void *v, size_t n) {
    kern_lock(); int r = kernel_proc_copyin(g_pid, (void *)v, (intptr_t)a, n); kern_unlock();
    return r ? -1 : 0;
}
static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
static uint32_t rdw(uint64_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
static int grd(uint64_t va, void *dst, size_t n) { return g_pid >= 0 && kernel_proc_copyout(g_pid, (intptr_t)va, dst, n) == 0; }

static void mh_probe(void) {
    g_mh_menu_off = 0;
    if (!g_mvfg_detected) return;
    uint64_t magic = 0;
    if (rd(g_base + MH_STATE_ADDR - 0x400000, &magic, 8) || magic != MH_MAGIC) {
        L("mh_probe: magic mismatch %#llx", (unsigned long long)magic);
        return;
    }
    uint64_t padread_got = 0;
    rd(g_base + MH_PAD_GOT_VA - 0x400000, &padread_got, 8);
    uint8_t buf[4096];
    if (rd(g_base + MH_STATE_ADDR - 0x400000, buf, sizeof buf)) return;
    for (int off = 128; off < 4000; off += 8) {
        uint64_t v; memcpy(&v, buf + off, 8);
        if (v == padread_got && padread_got != 0) {
            uint32_t test = 0;
            memcpy(&test, buf + off + 20, 4);
            if (test <= 1) {
                g_mh_menu_off = off + 20;
                L("mh_probe: fn_padread at +%d, menu_open at +%d (val=%u)", off, g_mh_menu_off, test);
                return;
            }
        }
    }
    L("mh_probe: fn_padread not found in mh_state");
}
static void mh_set_menu(int open) {
    if (!g_mh_menu_off) return;
    uint32_t v = (uint32_t)open;
    wr(g_base + MH_STATE_ADDR - 0x400000 + (uint64_t)g_mh_menu_off, &v, 4);
}

static uint32_t joaat(const char *s) {
    uint32_t h = 0;
    for (; *s; s++) { uint8_t c = (uint8_t)*s; if (c >= 'A' && c <= 'Z') c |= 0x20; h += c; h += h << 10; h ^= h >> 6; }
    h += h << 3; h ^= h >> 11; return h + (h << 15);
}

static int hexb(const char *h, uint8_t *o, int max) {
    int n = 0; for (; h[0] && h[1] && n < max; h += 2) { unsigned v; sscanf(h, "%2x", &v); o[n++] = (uint8_t)v; } return n;
}

// ---- physical memory access ----

static uint64_t proc_cr3(pid_t pid) {
    intptr_t proc = kernel_get_proc(pid); if (!proc || !KERNEL_OFFSET_VMSPACE_VM_PMAP) return 0;
    uint64_t vms = (uint64_t)kernel_getlong(proc + KERNEL_OFFSET_PROC_P_VMSPACE), d[2];
    if (!vms || kernel_copyout((intptr_t)(vms + KERNEL_OFFSET_VMSPACE_VM_PMAP + 32), d, sizeof d)) return 0;
    g_dmap = d[0] - d[1]; return d[1];
}

static uint64_t v2p(uint64_t va, uint64_t *lim) {
    uint64_t e = g_cr3 & 0x000ffffffffff000ull;
    for (int sh = 39; sh >= 12; sh -= 9) {
        e = (uint64_t)kernel_getlong((intptr_t)(g_dmap + e + ((va >> sh) & 0x1ff) * 8));
        if (!(e & 1)) return (uint64_t)-1;
        if ((e & 0x80) || sh == 12) {
            e &= (1ull << 52) - (1ull << sh); e |= va & ((1ull << sh) - 1);
            if (lim) *lim = (e | ((1ull << sh) - 1)) + 1; return e;
        }
        e &= 0x000ffffffffff000ull;
    }
    return (uint64_t)-1;
}

static int prw(uint64_t va, void *buf, size_t len, int w) {
    uint8_t *p = buf;
    while (len) {
        uint64_t lim = 0, pa = v2p(va, &lim); if (pa == (uint64_t)-1) return -1;
        size_t c = (size_t)(lim - pa); if (c > len) c = len; if (!c || lim <= pa) return -1;
        if (w ? kernel_copyin(p, (intptr_t)(g_dmap + pa), c) : kernel_copyout((intptr_t)(g_dmap + pa), p, c)) return -1;
        va += c; p += c; len -= c;
    }
    return 0;
}

// ---- scan for free bytes in a memory range (via physical access) ----

static int scan_free(uint32_t rva_start, uint32_t rva_end, size_t need, uint32_t *out) {
    uint8_t buf[4096];
    int run = 0;
    uint32_t run_start = 0;
    for (uint32_t a = rva_start; a < rva_end; ) {
        size_t chunk = (rva_end - a > sizeof buf) ? sizeof buf : (size_t)(rva_end - a);
        if (prw(g_base + a, buf, chunk, 0)) { a += (uint32_t)chunk; run = 0; continue; }
        for (size_t i = 0; i < chunk; i++) {
            if (buf[i] == 0) {
                if (run == 0) run_start = a + (uint32_t)i;
                if (++run >= (int)need) { *out = run_start; return 0; }
            } else {
                run = 0;
            }
        }
        a += (uint32_t)chunk;
    }
    return -1;
}

// ---- process finding ----

static int title_of_pid(pid_t pid, char out[16]) {
    uint8_t info[0x100]; memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return -1;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) { uint8_t c = info[i + k]; if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break; }
        if (k == 9) { memcpy(out, info + i, 9); out[9] = 0; return 0; }
    }
    return -1;
}

pid_t game_find_gta(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0; uint8_t *buf, *p; pid_t found = -1; char tid[16];
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) || !(buf = malloc(sz))) return -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return -1; }
    for (p = buf; p < buf + sz;) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0) break;
        p += ki->ki_structsize;
        if (ki->ki_pid <= 0 || strncmp(ki->ki_comm, "eboot.bin", 9)) continue;
        if (!title_of_pid(ki->ki_pid, tid) && !strcmp(tid, TITLE)) { found = ki->ki_pid; break; }
    }
    free(buf); return found;
}

pid_t game_get_pid(void) { return g_pid; }
int game_alive(void) {
    if (g_pid < 0 || !g_base) return 0;
    uint32_t v = 0;
    return grd(g_base, &v, 4) && v != 0;
}

static int port_busy(int port) {
    int s = socket(AF_INET, SOCK_DGRAM, 0); if (s < 0) return 0;
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int busy = bind(s, (struct sockaddr *)&a, sizeof a) != 0;
    close(s); return busy;
}

int game_init(game_log_fn log) {
    L = log;
    g_pid = game_find_gta();
    if (g_pid < 0) { L("game: GTA VI not running"); return -1; }
    g_base = 0x400000;
    // Coexistence: detect VI-Patch by its lock port (47991)
    g_vipatch_detected = port_busy(47991);
    if (g_vipatch_detected) L("game: VI-Patch detected (port 47991 busy)");

    // Coexistence: detect MVFG by its data directory (filesystem check is reliable
    // even before MVFG writes its reg_shared — it installs hooks late, after game init)
    g_clone = g_base + PAGE_RVA;

    struct stat sb;
    if (stat("/data/ps5-fg-auto.pid", &sb) == 0 ||
        (stat("/data/ps5-lsfg/", &sb) == 0 && (sb.st_mode & S_IFDIR))) {
        g_mvfg_detected = 1;
        ov_init(g_base, g_pid);
        ov_set_log((void (*)(const char *, ...))L);
        ov_load_themes();
        L("game: MVFG detected, will hijack station in-place (GPU overlay enabled)");
    }

    L("game: GTA VI pid %d, eboot base 0x%llx, clone at 0x%llx",
      (int)g_pid, (unsigned long long)g_base, (unsigned long long)g_clone);
    mh_probe();
    return 0;
}

// ---- vehicle detection ----

int game_in_vehicle(void) {
    if (g_pid < 0) return -1;
    uint64_t ped = 0, words = 0, tbl = 0, cbase = 0, cstride = 0;
    uint32_t id = 0, slots = 0, fl = 0;
    uint16_t w = 0;
    if (!grd(g_base + RVA_PED, &ped, 8) || !ped || !grd(ped + 0x9C, &id, 4)) return -1;
    if ((id & 0x3E0000) != 0x60000) return -1;
    if (!grd(g_base + RVA_ECS_STR, &slots, 4) || !grd(g_base + RVA_ECS_WRD, &words, 8) || !words) return -1;
    uint32_t idx = (id & 0x1FFFF) * slots + ECS_SLOT_VEH;
    if (!grd(words + (uint64_t)idx * 2, &w, 2)) return -1;
    if (w == 0xFFFF) return 0;
    if (!grd(g_base + RVA_ECS_TBL, &tbl, 8) || !tbl) return -1;
    if (!grd(tbl + ECS_SLOT_VEH * 0x10, &cbase, 8) || !grd(tbl + ECS_SLOT_VEH * 0x10 + 8, &cstride, 8)) return -1;
    if (!grd(w * cstride + cbase + 0x10, &fl, 4)) return -1;
    return (fl & VEH_FLAG_IN) ? 1 : 0;
}

// ---- radio wheel injection ----

// Station mode skips game_add_custom, so only wait for the radio object to be ready.
int game_wait_obj(void) {
    if (g_pid < 0) return -1;
    g_obj = rq(g_base + OBJ_RVA);
    if (!g_obj) return -1;
    uint32_t count = rdw(g_obj + O_COUNT);
    if (count < 141 || count > 255) return -1;
    L("game: radio object %llx, %u stations", (unsigned long long)g_obj, count);
    return 0;
}

int game_add_custom(void) {
    if (g_pid < 0) { L("game_add: no game"); return -1; }
    g_obj = rq(g_base + OBJ_RVA);
    if (!g_obj) { L("game_add: radio object is 0"); return -1; }
    uint32_t count = rdw(g_obj + O_COUNT), wheel = rdw(g_obj + O_WHEEL);
    L("game_add: obj %llx count %u wheel %u", (unsigned long long)g_obj, count, wheel);
    if (count < 141 || count > 255 || (wheel != 22 && wheel != 23)) {
        L("game_add: unexpected count/wheel (%u/%u)", count, wheel);
        return -1;
    }

    static uint64_t list[256];
    if (rd(g_obj + O_LIST, list, 8 * (count + 1))) { L("game_add: list read failed"); return -1; }

    // Coexistence: check if another payload (VI-Patch) already has Custom in the wheel
    // by looking for any station whose asset name hash is RC_HASH or VIP_RADIO_CUSTOM
    int in_list = -1;
    for (uint32_t i = 0; i < count; i++) if (list[i] == g_clone) in_list = (int)i;

    if (in_list < 0 && g_vipatch_detected) {
        for (uint32_t i = 0; i < wheel; i++) {
            if (!list[i]) continue;
            uint64_t as = 0; uint32_t h = 0;
            if (!rd(list[i] + ST_ASSET, &as, 8) && as && !rd(as + 8, &h, 4) && h == RC_HASH) {
                g_clone = list[i];
                g_ext_custom = 1;
                L("game_add: VI-Patch Custom station found at index %u (%llx), attaching", i, (unsigned long long)g_clone);
                game_ui_entry();
                return 0;
            }
        }
    }

    if (in_list >= 0)
        L("game_add: Custom already in list (index %d), refreshing", in_list);

    uint64_t cur = rq(g_obj + O_CUR);
    uint64_t tpl = 0;
    int tpl_idx = -1;
    static uint8_t st[ST_SIZE];
    for (uint32_t i = 1; i < wheel && !tpl; i++) {
        if (list[i] == cur || !list[i] || rd(list[i], st, ST_SIZE)) continue;
        uint64_t s0, s18, s198, s270;
        memcpy(&s0, st, 8); memcpy(&s18, st + 0x18, 8); memcpy(&s198, st + 0x198, 8); memcpy(&s270, st + 0x270, 8);
        if (s0 == list[i] && s18 == s0 + 0x20 && s198 == s0 + 0x1A0 && s270 == s0 + 0x278) { tpl = list[i]; tpl_idx = (int)i; }
    }
    if (!tpl) { L("game_add: no sane idle wheel station found"); return -1; }

    uint64_t asset; memcpy(&asset, st + ST_ASSET, 8);
    static uint8_t as[AS_MAX];
    if (!asset || rd(asset, as, AS_MAX)) { L("game_add: template asset unreadable"); return -1; }
    uint32_t alen = AS_MAX;
    for (uint32_t k = 12; k + 5 <= AS_MAX; k++)
        if (as[k] == 0x10 && as[k + 2] == 0xa0 && as[k + 3] == 0xaa && as[k + 4] == 0xaa) { alen = k; break; }

    // MVFG mode: hijack one idle station in-place
    if (g_mvfg_detected && in_list < 0) {
        uint32_t h = joaat("VIP_RADIO_CUSTOM");
        wr(asset + 8, &h, 4);
        if (alen > 0x48) { uint32_t z = 0; wr(asset + 0x3c, &z, 4); }
        { uint32_t z = 0; wr(asset + 0x38, &z, 4); }
        { uint32_t m1 = 0xFFFFFFFFu; wr(tpl + 0x624, &m1, 4); }
        g_clone = tpl;
        L("game_add: MVFG — hijacked station index %d (%llx) as Custom, hash %08x",
          tpl_idx, (unsigned long long)tpl, h);
        game_ui_entry();
        return 0;
    }

    uint64_t c0 = g_clone, c18 = g_clone + 0x20, c198 = g_clone + 0x1A0, c270 = g_clone + 0x278, ca = g_clone + AS_OFF;
    memcpy(st, &c0, 8); memcpy(st + 0x18, &c18, 8); memcpy(st + 0x198, &c198, 8); memcpy(st + 0x270, &c270, 8);
    memcpy(st + ST_ASSET, &ca, 8);

    {
        uint32_t z32 = 0, ten = 0xa; uint64_t z64 = 0, m1 = ~0ull, x7f = 0x7f, c178 = 0x3e800000000ull, ff = 0xffffffffull, c3a8 = 0xbff0000000000000ull;
        memcpy(st + 0x14, &z32, 4); memset(st + 0x20, 0, 0x100);
        memcpy(st + 0x120, &ten, 4); memcpy(st + 0x124, &z64, 8); memcpy(st + 0x12c, &z32, 4);
        memset(st + 0x160, 0, 0x30); memcpy(st + 0x168, &m1, 8); memcpy(st + 0x170, &x7f, 8); memcpy(st + 0x178, &c178, 8);
        memcpy(st + 0x338, &ff, 8); memcpy(st + 0x340, &z32, 4); memcpy(st + 0x348, &x7f, 8); memcpy(st + 0x350, &x7f, 8);
        memset(st + 0x358, 0, 0x10); memset(st + 0x370, 0, 0x38); memcpy(st + 0x3a8, &c3a8, 8);
        memset(st + 0x3ef, 0, 0x612 - 0x3ef);
    }

    uint32_t h = joaat("VIP_RADIO_CUSTOM"); memcpy(as + 8, &h, 4);
    if (alen > 0x48) { uint32_t z = 0; memcpy(as + 0x3c, &z, 4); memset(as + 0x40, 0, alen - 0x40); }
    { uint32_t z = 0; memcpy(as + 0x38, &z, 4); }

    static uint8_t zero[0x1000 - AS_OFF];
    if (wr(g_clone + AS_OFF, zero, sizeof zero) || wr(g_clone + AS_OFF, as, alen) || wr(g_clone, st, ST_SIZE)) {
        L("game_add: clone write failed"); return -1;
    }

    // D1: no physical slot for clone
    { uint32_t m1 = 0xFFFFFFFFu; wr(g_clone + 0x624, &m1, 4); }

    L("game_add: clone at %llx, name hash %08x", (unsigned long long)g_clone, h);

    if (in_list >= 0) {
        uint32_t one = 1; wr(g_obj + O_CHANGE, &one, 4);
        L("game_add: Custom refreshed in place");
        game_ui_entry();
        return 0;
    }

    uint32_t c1 = count + 1, w1 = wheel + 1, one = 1;
    int r = wr(g_obj + O_LIST + 8ull * count, &list[wheel], 8);
    if (!r) r = wr(g_obj + O_COUNT, &c1, 4);
    if (!r) r = wr(g_obj + O_LIST + 8ull * wheel, &g_clone, 8);
    if (!r) r = wr(g_obj + O_WHEEL, &w1, 4);
    if (!r) r = wr(g_obj + O_CHANGE, &one, 4);
    if (r) { L("game_add: list write failed"); return -1; }
    L("game_add: Custom station added to wheel (slot %u)", wheel);

    game_ui_entry();
    return 0;
}

// ---- the GTA6-FM station on the wheel: the game's hidden station The Vault carries our audio (passthru.c) ----
// Method after VI-Patch's "radio inject" Custom station (github.com/ZiZc3/VI-Patch, vipatch.c ri_unlock / ri_song /
// ri_label), with The Vault as host: VI-Patch's Mud Club (0xFD094486) has no playable audio of its own (VI-Patch
// replaces its wave player), and the passthrough needs the game's own stream to feed.
//  - wheel: the radio update (around 0x6A9FC09) rebuilds the wheel every frame from the stations whose asset flags
//    (u32 at asset+1) are not hidden ((f & 0xC) == 4 or (f & 0x30) == 0x10), so a list edit alone is undone at once;
//    The Vault's hidden bit 0x4 is cleared instead (+ radio +0x978 = list changed) and the game puts it on the wheel.
//  - name: The Vault's UI row ([obj+8], 0x18 B {hash, text key, u64 icon key}) gets text key 0xFD094486, whose text
//    object ({vtable 0xA7B7D20, char *}) the name capture finds; its string pointer goes to one of two bss buffers
//    of ours, used in turn: "<name>~n~<title>~n~<artist>~n~~n~<controls>" (~n~ = the game's line break).
//  - no song line: "current track of a station" 0x1B482B0 returns NULL for it (25-byte cave chained in front of
//    whatever jump is on that site).
#define ST_TEXT_KEY     0xFD094486u   // text key the name capture handles (the Custom copy's / Mud Club's)
// label buffers, used in turn, 192 B each: 0xE7C6CC0..0xE7C6E40 (NAME_BUF + the old 128-byte label area; NAME_BUF
// is not written in station mode: game_update_name is a no-op there). The capture cave only touches 0xE7C7180..7200.
#define ST_LBL_A    0xE7C6CC0u
#define ST_LBL_B    0xE7C6D80u
#define ST_LBL_N    0xC0u
#define ST_BLANK_VAR 0xE7C6E78u
#define ST_CAVE     0x8F6B5A0u
#define NT_SITE     0x1B482B0u
#define VAULT_HASH  0x914C61B6u
static uint64_t g_st;

static void st_blank(void) {
    uint64_t site = g_base + NT_SITE, cave = g_base + ST_CAVE, var = g_base + ST_BLANK_VAR;
    if (prw(var, &g_st, 8, 1)) { L("station: blank var write failed"); return; }
    uint8_t s[5]; if (prw(site, s, 5, 0)) { L("station: track site unreadable"); return; }
    if (s[0] != 0xe9) { L("station: track site %02x.. is not a jump: song line not blanked", s[0]); return; }
    int32_t rel; memcpy(&rel, s + 1, 4);
    uint64_t old = site + 5 + (int64_t)rel;
    if (old == cave) { L("station: song line blank already in"); return; }
    uint8_t c[25] = { 0x48, 0x8b, 0x05, 0, 0, 0, 0, 0x48, 0x85, 0xc0, 0x74, 0x08, 0x48, 0x39, 0xc7, 0x75, 0x03, 0x31, 0xc0, 0xc3, 0xe9 };
    int32_t r1 = (int32_t)(var - (cave + 7)), r2 = (int32_t)(old - (cave + 25));
    memcpy(c + 3, &r1, 4); memcpy(c + 21, &r2, 4);
    uint8_t cur[0x40]; if (prw(cave, cur, sizeof cur, 0)) { L("station: cave area unreadable"); return; }
    if (memcmp(cur, c, sizeof c)) {
        for (size_t i = 0; i < sizeof cur; i++) if (cur[i]) { L("station: cave area 0x%x not free: song line not blanked", ST_CAVE); return; }
        if (prw(cave, c, sizeof c, 1) || prw(cave, cur, sizeof c, 0) || memcmp(cur, c, sizeof c)) { L("station: cave write failed"); return; }
    }
    int32_t nrel = (int32_t)(cave - (site + 5));
    if (prw(site + 1, &nrel, 4, 1)) { L("station: site write failed"); return; }
    L("station: song line blank in (site 0x%x -> 0x%x, chained to %llx)", NT_SITE, ST_CAVE, (unsigned long long)old);
}

// Puts The Vault on the wheel as our station; returns its station pointer (0 = failed).
uint64_t game_station_setup(void) {
    if (g_pid < 0 || !(g_obj = rq(g_base + OBJ_RVA))) return 0;
    uint32_t count = rdw(g_obj + O_COUNT);
    if (!count || count > 255) return 0;
    static uint64_t list[256];
    if (rd(g_obj + O_LIST, list, 8ull * count)) return 0;
    uint64_t st = 0, as = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t a = list[i] ? rq(list[i] + ST_ASSET) : 0; uint32_t h = a ? rdw(a + 8) : 0;
        if (!a) continue;
        if (h == VAULT_HASH) { st = list[i]; as = a; }
        if (list[i] == g_clone && g_clone) {           // a silent Custom copy from an earlier speaker-mode run: hide it
            uint8_t f = 0; rd(a + 1, &f, 1);
            if (!(f & 4)) { uint8_t nf = f | 4; L("station: hiding the old Custom copy (flags %02x -> %02x) rc %d", f, nf, wr(a + 1, &nf, 1)); }
        }
    }
    if (!st) { L("station: The Vault %08x not in the list", VAULT_HASH); return 0; }
    int r = 0; uint8_t one = 1;
    uint8_t vf = 0; rd(as + 1, &vf, 1);
    if (vf & 4) { uint8_t nf = vf & ~4; L("station: The Vault on the wheel (flags %02x -> %02x) rc %d", vf, nf, (r |= wr(as + 1, &nf, 1))); }
    r |= wr(g_obj + O_CHANGE, &one, 1);
    // The Vault's UI row asks text key 0xFD094486: the name capture finds that text object, game_station_label fills it
    uint64_t tab = rq(g_obj + O_TAB); uint16_t cnt = 0; rd(g_obj + O_TAB_CNT, &cnt, 2);
    int vi = -1;
    for (int i = 0; tab && i < cnt && i < 64; i++) if (rdw(tab + (uint64_t)i * 0x18) == VAULT_HASH) vi = i;
    if (vi < 0) L("station: no UI row for The Vault (%u rows): game name stays", cnt);
    else {
        uint32_t tk = rdw(tab + (uint64_t)vi * 0x18 + 4), nk = ST_TEXT_KEY;
        if (tk != nk) L("station: The Vault's UI row %d text key %08x -> %08x rc %d", vi, tk, nk, wr(tab + (uint64_t)vi * 0x18 + 4, &nk, 4));
    }
    L("station: station = The Vault %llx, rc %d", (unsigned long long)st, r);
    g_st = st;
    st_blank();
    return r ? 0 : st;
}

// Wheel label of the station (< ST_LBL_N bytes; cut on a UTF-8 boundary). Call often: it only writes on change.
static void game_station_label_changed(void);
void game_station_label(const char *text) {
    static char last[ST_LBL_N]; static uint64_t lobj;
    game_cap_poll();
    uint64_t obj = g_cap_tobj, vt = 0, str = 0, a = g_base + ST_LBL_A, b = g_base + ST_LBL_B;
    if (!obj || rd(obj, &vt, 8) || vt != g_base + 0xA7B7D20u - 0x400000u || rd(obj + 8, &str, 8) || !str) return;
    if (obj != lobj) { lobj = obj; last[0] = 0; }
    int mine = str == a || str == b;
    if (!mine) {            // only while it still holds the station's own name (the game may reuse the object)
        static const char want[] = "Thrillbilly Mud Club Radio"; char cur[sizeof want] = {0};
        if (rd(str, cur, sizeof want - 1) || (memcmp(cur, want, sizeof want - 1) && memcmp(cur, "Custom\0illy Mud Club Radio", sizeof want - 1))) return;
        last[0] = 0;
    }
    char t[ST_LBL_N]; size_t n = strlen(text);
    if (n > ST_LBL_N - 1) { n = ST_LBL_N - 1; while (n && ((unsigned char)text[n] & 0xC0) == 0x80) n--; while (n && text[n - 1] == '~') n--; }
    memcpy(t, text, n); t[n] = 0;
    if (mine && last[0]) { char now[ST_LBL_N] = {0}; size_t l = strlen(last) + 1; if (prw(str, now, l, 0) || memcmp(now, last, l)) last[0] = 0; }
    if (!strcmp(t, last)) return;
    uint64_t buf = str == a ? b : a;
    if (prw(buf, t, n + 1, 1) || wr(obj + 8, &buf, 8)) { L("station: label write failed"); return; }
    if (mine) prw(str, t, n + 1, 1);   // the old buffer too: a view still holding it shows the new text
    strcpy(last, t);
    game_station_label_changed();                         // the open wheel shows it only after a rebuild (live label)
    static char logged[ST_LBL_N];
    if (strcmp(logged, t)) { strcpy(logged, t); L("station: wheel label \"%s\"", t); }
}

// ---- D5: UI entry patching (name in wheel) ----

#define ICON_DONOR 0x914C61B6u

static void game_ui_entry(void) {
    if (!g_obj) return;
    uint64_t tab = 0; uint16_t cnt = 0; uint32_t wheel = 0;
    rd(g_obj + O_TAB, &tab, 8); rd(g_obj + O_TAB_CNT, &cnt, 2); rd(g_obj + O_WHEEL, &wheel, 4);
    if (!tab || !cnt || cnt > 64 || wheel > 64) { L("game_ui: table not as expected"); return; }
    static uint8_t t[64 * 0x18]; static uint64_t list[64];
    if (rd(tab, t, (size_t)cnt * 0x18) || rd(g_obj + O_LIST, list, 8ull * wheel)) { L("game_ui: table unreadable"); return; }

    for (uint32_t i = 0; i < wheel; i++) {
        uint64_t as = 0; uint32_t h = 0;
        if (list[i] && !rd(list[i] + ST_ASSET, &as, 8) && as && !rd(as + 8, &h, 4) && h == 0xFD094486u) {
            L("game_ui: station fd094486 on wheel (index %u): skip", i); return;
        }
    }
    uint64_t donor_icon = 0;
    int donor_on_wheel = 0;
    for (int i = 0; i < cnt; i++) {
        uint32_t h; memcpy(&h, t + i * 0x18, 4);
        if (h == ICON_DONOR) { memcpy(&donor_icon, t + i * 0x18 + 8, 8); break; }
    }
    if (donor_icon) {
        for (uint32_t i = 0; i < wheel; i++) {
            uint64_t as = 0; uint32_t h = 0;
            if (list[i] && !rd(list[i] + ST_ASSET, &as, 8) && as && !rd(as + 8, &h, 4) && h == ICON_DONOR)
                { donor_on_wheel = 1; donor_icon = 0; break; }
        }
    }

    for (int i = 0; i < cnt; i++) {
        uint32_t h; memcpy(&h, t + i * 0x18, 4);
        if (h == RC_HASH) {
            uint64_t cur_icon = 0;
            memcpy(&cur_icon, t + i * 0x18 + 8, 8);
            if (donor_icon && cur_icon != donor_icon) {
                int r = wr(tab + (uint64_t)i * 0x18 + 8, &donor_icon, 8);
                L("game_ui: icon updated on existing entry %d (rc %d)", i, r);
            } else {
                L("game_ui: Custom entry already present, icon %s", cur_icon ? "ok" : "none");
            }
            return;
        }
    }

    for (int i = 0; i < cnt; i++) {
        uint32_t h; memcpy(&h, t + i * 0x18, 4);
        if (h != 0xFD094486u) continue;
        uint32_t ne[4] = { RC_HASH, 0xFD094486u, 0, 0 };
        int r = wr(tab + (uint64_t)i * 0x18, ne, 16);
        if (donor_icon)
            r |= wr(tab + (uint64_t)i * 0x18 + 8, &donor_icon, 8);
        L("game_ui: entry %d patched, icon %s (rc %d)", i,
          donor_icon ? "donor" : (donor_on_wheel ? "none (donor on wheel)" : "none"), r);
        return;
    }
    L("game_ui: fd094486 not found in table");
}

// ---- Name capture cave: writes "Custom" into the game's text object ----

static void game_cap_install(void) {
    if (!g_cr3) return;
    uint8_t site[8], cave[179], cur[179];
    hexb(CAP_HEX, cave, sizeof cave);
    if (prw(g_base + CAP_SITE, site, 8, 0)) { L("game_cap: site unreadable"); return; }

    uint32_t cave_rva = CAP_CAVE;
    uint32_t res_rva = CAP_RES;
    int relocated = 0;

    if (g_mvfg_detected) {
        uint32_t nc = 0, nr = 0;
        if (scan_free(0x8F60000u, 0x8F6A000u, 256, &nc) ||
            scan_free(0xE7B0000u, 0xE7C5500u, 128, &nr)) {
            L("game_cap: MVFG — no free space for cave relocation");
            return;
        }
        int32_t cave_delta = (int32_t)(CAP_CAVE - nc);
        int32_t res_delta  = (int32_t)(nr - CAP_RES);
        static const uint8_t res_offs[] = { 0x1C, 0x23, 0x38, 0x57, 0x9F };
        static const uint8_t fix_offs[] = { 0x6C, 0xAF };
        for (int i = 0; i < 5; i++) {
            int32_t d; memcpy(&d, cave + res_offs[i], 4);
            d += cave_delta + res_delta;
            memcpy(cave + res_offs[i], &d, 4);
        }
        for (int i = 0; i < 2; i++) {
            int32_t d; memcpy(&d, cave + fix_offs[i], 4);
            d += cave_delta;
            memcpy(cave + fix_offs[i], &d, 4);
        }
        cave_rva = nc; res_rva = nr; relocated = 1;
        L("game_cap: relocated cave %x->%x, res %x->%x", CAP_CAVE, nc, CAP_RES, nr);
    }

    int standalone = memcmp(site, CAP_SITE_PAY, 8) != 0;
    if (standalone) {
        L("game_cap: standalone hook (site not payload names)");
        memcpy(g_cap_site_bak, site, 8);
        int32_t miss_off = (int32_t)(179 - 13);
        cave[9]  = (uint8_t)(miss_off);
        cave[10] = (uint8_t)(miss_off >> 8);
        cave[11] = (uint8_t)(miss_off >> 16);
        cave[12] = (uint8_t)(miss_off >> 24);
    }

    if (prw(g_base + cave_rva, cur, sizeof cur, 0)) { L("game_cap: cave area unreadable"); return; }
    for (size_t i = 0; i < sizeof cur; i++) if (cur[i] && cur[i] != cave[i]) { L("game_cap: cave area not free"); return; }

    static const uint8_t z[0x80];
    if (prw(g_base + res_rva, (void *)z, sizeof z, 1)) { L("game_cap: res zero failed"); return; }
    if (prw(g_base + cave_rva, cave, sizeof cave, 1)) { L("game_cap: cave write failed"); return; }

    if (standalone) {
        uint8_t tramp[13];
        memcpy(tramp, site, 8);
        if (site[0] == 0xe8 || site[0] == 0xe9) {
            int32_t orig_off; memcpy(&orig_off, site + 1, 4);
            int32_t adj = (int32_t)(CAP_SITE - cave_rva - 179);
            int32_t new_off = orig_off + adj;
            memcpy(tramp + 1, &new_off, 4);
        }
        tramp[8] = 0xe9;
        int32_t back = (int32_t)((CAP_SITE + 8) - (cave_rva + 179 + 8 + 5));
        memcpy(tramp + 9, &back, 4);
        if (prw(g_base + cave_rva + 179, tramp, 13, 1)) { L("game_cap: trampoline write failed"); return; }

        uint8_t jmp[8];
        jmp[0] = 0xe9;
        int32_t fwd = (int32_t)(cave_rva - (CAP_SITE + 5));
        memcpy(jmp + 1, &fwd, 4);
        jmp[5] = 0x90; jmp[6] = 0x90; jmp[7] = 0x90;
        if (prw(g_base + CAP_SITE, jmp, 8, 1)) { L("game_cap: site hook write failed"); return; }
    } else {
        uint8_t jmp[8] = { 0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
        int32_t fwd = (int32_t)(cave_rva - (CAP_SITE + 5));
        memcpy(jmp + 1, &fwd, 4);
        if (prw(g_base + CAP_SITE, jmp, 8, 1)) {
            L("game_cap: capture install write failed");
            prw(g_base + CAP_SITE, (void *)CAP_SITE_PAY, 8, 1);
            return;
        }
    }

    g_cap_installed = 1;
    g_cap_standalone = standalone;
    g_cap_cave_rva = cave_rva;
    g_cap_res_rva = res_rva;
    L("game_cap: name capture installed at %x (%s%s)",
      cave_rva, standalone ? "standalone" : "chained", relocated ? ", relocated" : "");
}

static void game_cap_poll(void) {
    if (g_cap_installed != 1) return;
    uint32_t hits = 0; uint64_t obj = 0;
    if (prw(g_base + g_cap_res_rva + 8, &hits, 4, 0) || !hits) return;
    prw(g_base + g_cap_res_rva, &obj, 8, 0);

    // Restore site now that we have the text object — stop the cave from
    // overwriting "Custom" on every lookup so game_update_name can set the title
    if (g_cap_standalone) prw(g_base + CAP_SITE, g_cap_site_bak, 8, 1);
    else prw(g_base + CAP_SITE, (void *)CAP_SITE_PAY, 8, 1);

    g_cap_installed = 2;

    uint64_t vt = 0, str = 0; char old[64] = {0};
    if (!obj || rd(obj, &vt, 8) || rd(obj + 8, &str, 8) || !str || rd(str, old, sizeof old - 1)) {
        L("game_cap: object %llx unreadable (hits %u)", (unsigned long long)obj, hits); return;
    }
    size_t n = strnlen(old, sizeof old - 1);
    L("game_cap: text object %llx string %llx \"%s\" (hits %u)", (unsigned long long)obj, (unsigned long long)str, old, hits);

    if (vt != g_base + 0xA7B7D20u - 0x400000u) { L("game_cap: unexpected vtable: not written"); return; }
    g_cap_tobj = obj;
    if (!strncmp(old, "Custom", 7)) { L("game_cap: already \"Custom\""); return; }
    if (n < 7) { L("game_cap: text too short (%u)", (unsigned)n); return; }

    static const char nw[7] = { 'C', 'u', 's', 't', 'o', 'm', 0 };
    int r = wr(str, nw, 7);
    L("game_cap: wrote \"Custom\" rc %d", r);
}

// BSS buffer for persistent name text (survives game text refreshes)
#define NAME_BUF  0xE7C6CC0u
#define NAME_LEN  128

void game_update_name(const char *title) {
    if (g_st) return;   // station mode: the captured string is the wheel label buffer, game_station_label owns it
    if (!g_cap_tobj) {
        if (g_cap_installed == 2) return;
        if (!g_mvfg_detected) return;
        // MVFG mode: no capture cave, skip text object writes
        return;
    }
    if (g_cap_installed != 2) return;

    uint64_t vt = 0, str = 0;
    if (rd(g_cap_tobj, &vt, 8) || rd(g_cap_tobj + 8, &str, 8) || !str) return;
    if (vt != g_base + 0xA7B7D20u - 0x400000u) return;

    const char *text = (title && title[0]) ? title : "GTA6-FM";
    size_t tl = strlen(text);
    if (tl > 30) tl = 30;
    char buf[32]; memcpy(buf, text, tl); buf[tl] = 0;

    char cur[32] = {0};
    rd(str, cur, sizeof cur - 1);
    if (strncmp(cur, buf, tl + 1))
        wr(str, buf, tl + 1);

    if (!g_mvfg_detected)
        wr(g_base + NAME_BUF, buf, tl + 1);
}

// ---- emitter scanning ----

static uint64_t scan_emitters(uint64_t want) {
    if (!g_obj) return 0;
    uint32_t n = rdw(g_obj + O_MAPN); uint64_t tb = rq(g_obj + O_MAPB), hit = 0, any = 0;
    if (!n || !tb || n > 4096) return 0;
    static uint8_t bk[0x110];
    for (uint32_t b = 0; b < n; b++) {
        if (rd(tb + (uint64_t)b * 0x110, bk, sizeof bk)) break;
        for (int s = 0; s < 16; s++) {
            if (bk[s] & 0x80) continue;
            uint64_t k, e; memcpy(&k, bk + 0x10 + s * 16, 8); memcpy(&e, bk + 0x18 + s * 16, 8);
            if (!e) continue;
            uint64_t st = rq(e + E_ST); uint8_t on = 0; rd(e + E_ON, &on, 1);
            if (st == want && want) { if (on) hit = e; else if (!any) any = e; }
        }
    }
    return hit ? hit : any;
}

// ---- cave installation ----

int game_install_caves(void) {
    if (g_pid < 0 || !g_obj) { L("game_caves: no game/obj"); return -1; }
    g_cr3 = proc_cr3(g_pid);
    if (!g_cr3) { L("game_caves: no page table"); return -1; }

    if (g_mvfg_detected) {
        pad_dmap_resolve();
        L("game_caves: MVFG owns cave region, skipping cave installation");
        L("game_caves: running without silent-audio and radio-off detection");
        game_cap_install();
        return 0;
    }

    // --- skip cave ---
    uint8_t site[8], cave[sizeof SKIP_CAVE / 2], cur[sizeof cave];
    int cn = hexb(SKIP_CAVE, cave, sizeof cave);
    if (prw(g_base + S_SITE, site, 8, 0)) { L("game_caves: skip site read failed"); return -1; }
    int skip_ours = site[0] == 0xe9;
    if (!skip_ours && memcmp(site, S_ORIG, 8)) { L("game_caves: skip site not original"); return -1; }
    if (prw(g_base + S_CAVE, cur, cn, 0)) { L("game_caves: skip cave read failed"); return -1; }

    int skip_occupied = 0;
    for (int i = 0; i < cn; i++) if (cur[i] && cur[i] != cave[i]) { skip_occupied = 1; break; }

    if (skip_occupied && g_vipatch_detected) {
        L("game_caves: skip cave occupied by VI-Patch, reusing");
        g_caves_installed = 1;
        g_ext_caves = 1;
    } else {
        uint32_t z[2] = { 0, 0 };
        if (prw(g_base + S_ON, z, 8, 1)) { L("game_caves: bss words not writable"); return -1; }
        prw(g_base + S_CAVE, cave, cn, 1);
        if (!skip_ours) {
            int32_t rel = (int32_t)(S_CAVE - (S_SITE + 5));
            uint8_t j[8] = { 0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
            memcpy(j + 1, &rel, 4);
            prw(g_base + S_SITE, j, 8, 1);
        }
        uint32_t on = 1; prw(g_base + S_ON, &on, 4, 1);
        g_caves_installed = 1;
        L("game_caves: skip cave installed");
    }

    // --- off cave ---
    uint8_t osite[7], ocave[sizeof OFF_CAVE / 2], ocur[sizeof ocave];
    int ocn = hexb(OFF_CAVE, ocave, sizeof ocave);
    if (prw(g_base + SITE, osite, 7, 0)) { L("game_caves: off site read failed"); return 0; }
    int off_site_ours = osite[0] == 0xe9;
    if (!off_site_ours && memcmp(osite, SITE_ORIG, 7)) {
        L("game_caves: off site already hooked by another payload, reusing");
        g_offcave_installed = 1;
        goto cap;
    }
    if (prw(g_base + CAVE_OFF, ocur, ocn, 0)) { L("game_caves: off cave read failed"); return 0; }

    int off_occupied = 0;
    for (int i = 0; i < ocn; i++) if (ocur[i] && ocur[i] != ocave[i]) { off_occupied = 1; break; }

    if (off_occupied && g_vipatch_detected) {
        L("game_caves: off cave occupied by VI-Patch, reusing");
        g_offcave_installed = 1;
    } else {
        uint8_t words[0x14]; memset(words, 0, sizeof words);
        prw(g_base + REQP, words, sizeof words, 1);
        prw(g_base + CAVE_OFF, ocave, ocn, 1);
        if (!off_site_ours) {
            int32_t rel = (int32_t)(CAVE_OFF - (SITE + 5));
            uint8_t jmp[7] = { 0xe9, 0, 0, 0, 0, 0x90, 0x90 };
            memcpy(jmp + 1, &rel, 4);
            prw(g_base + SITE, jmp, 7, 1);
        }
        g_offcave_installed = 1;
        L("game_caves: off cave installed");
    }
cap:

    game_cap_install();
    return 0;
}

int game_coexist_info(void) { return g_vipatch_detected | (g_mvfg_detected << 1); }

static const struct { uint32_t hash; const char *name; } g_stations[] = {
    { 0xf60cf1ea, "Custom" },      /* [1] our injected station */
    { 0xf3992334, "Station 1" },   /* [0] */
    { 0x5869fb39, "Station 3" },   /* [2] */
    { 0xe3d4f136, "Station 4" },   /* [3] */
    { 0xa9a65866, "Station 5" },   /* [4] */
    { 0xcbc02b72, "Station 6" },   /* [5] */
    { 0x6c585bec, "Station 7" },   /* [6] */
    { 0x89290e4e, "Station 8" },   /* [7] */
    { 0xbd3ee99f, "Station 9" },   /* [8] */
    { 0xbd4f1e73, "Station 10" },  /* [9] */
    { 0xef31c3e4, "Station 11" },  /* [10] */
    { 0x0d1d1def, "Station 12" },  /* [11] */
    { 0x1e46dd6f, "Station 13" },  /* [12] */
    { 0x2d31ab60, "Station 14" },  /* [13] */
    { 0xcbecb4f9, "Station 15" },  /* [14] */
    { 0x52d5c2c4, "Station 16" },  /* [15] */
    { 0xcbca9aa8, "Station 17" },  /* [16] */
    { 0xa7e557a1, "Station 18" },  /* [17] */
    { 0xf7aa5da0, "Station 19" },  /* [18] */
    { 0xc93a6878, "Station 20" },  /* [19] */
    { 0x8aa15692, "Station 21" },  /* [20] */
    { 0xacbc6409, "Station 22" },  /* [21] */
    { 0, NULL }
};

const char *game_station_name(uint32_t hash) {
    for (int i = 0; g_stations[i].name; i++)
        if (g_stations[i].hash == hash) return g_stations[i].name;
    return NULL;
}

uint32_t game_current_station_hash(void) {
    if (g_pid < 0 || !g_obj) return 0;
    uint64_t cur = rq(g_obj + O_CUR);
    if (!cur) return 0;
    uint64_t as = 0;
    if (rd(cur + ST_ASSET, &as, 8) || !as) return 0;
    uint32_t h = 0;
    rd(as + 8, &h, 4);
    return h;
}

void game_dump_stations(void) {
    if (!g_obj) return;
    uint32_t wheel = rdw(g_obj + O_WHEEL);
    if (!wheel || wheel > 64) return;
    static uint64_t list[64];
    if (rd(g_obj + O_LIST, list, 8ull * wheel)) return;
    L("station-dump: %u stations on wheel", wheel);
    for (uint32_t i = 0; i < wheel; i++) {
        if (!list[i]) continue;
        uint64_t as = 0;
        if (rd(list[i] + ST_ASSET, &as, 8) || !as) continue;
        uint32_t h = 0; rd(as + 8, &h, 4);
        const char *kn = game_station_name(h);
        L("  [%u] %08x %s", i, h, kn ? kn : "?");
    }
}

int game_station_is_custom(void) {
    if (g_pid < 0 || !g_obj) return -1;
    uint64_t cur = rq(g_obj + O_CUR);
    return (cur == g_clone) ? 1 : 0;
}

void game_cleanup_caves(void) {
    if (g_pid < 0 || !g_cr3) return;
    if (g_ext_caves) { L("game_caves: external caves, skipping cleanup"); return; }
    if (g_caves_installed) {
        uint32_t off = 0;
        prw(g_base + S_ON, &off, 4, 1);
        usleep(200000);
        prw(g_base + S_SITE, (void *)S_ORIG, 8, 1);
        L("game_caves: skip cave removed");
    }
    if (g_offcave_installed) {
        prw(g_base + SITE, (void *)SITE_ORIG, 7, 1);
        L("game_caves: off cave removed");
    }
    if (g_cap_installed == 1) {
        if (g_cap_standalone) prw(g_base + CAP_SITE, g_cap_site_bak, 8, 1);
        else prw(g_base + CAP_SITE, (void *)CAP_SITE_PAY, 8, 1);
        L("game_cap: site restored");
    }
    g_caves_installed = 0;
    g_offcave_installed = 0;
    g_cap_installed = 0;
}

// ---- poll: D3 logic - is Custom the active station? ----

int game_poll_custom(void) {
    if (g_pid < 0 || !g_obj) return -1;

    game_cap_poll();


    uint64_t veh = rq(g_obj + O_VEH);
    uint64_t f68 = rq(g_obj + O_CUR);
    uint8_t on = 0; rd(g_obj + O_RADIO_ON, &on, 1);

    if (!f68) return -1;

    int is_custom = (f68 == g_clone && veh && on == 1);

    if (is_custom && g_offcave_installed) {
        uint64_t em = scan_emitters(g_clone);
        if (em) {
            uint8_t eon = 0; rd(em + E_ON, &eon, 1);
            if (eon) {
                uint32_t v = 2; uint64_t p = em;
                prw(g_base + REQV, &v, 4, 1);
                prw(g_base + REQP, &p, 8, 1);
            }
        }
    }

    return is_custom ? 1 : 0;
}

// ---- auto-tune: force the game's current station to Custom ----

void game_tune_custom(void) {
    if (g_pid < 0 || !g_obj || !g_clone) return;
    uint64_t cur = rq(g_obj + O_CUR);
    if (cur == g_clone) return;
    wr(g_obj + O_CUR, &g_clone, 8);
    uint32_t one = 1;
    wr(g_obj + O_CHANGE, &one, 4);
    L("game_tune: forced station to Custom");
}

// station mode: the same, to the GTA6-FM station (The Vault)
void game_tune_station(void) {
    if (g_pid < 0 || !g_obj || !g_st) return;
    if (rq(g_obj + O_CUR) == g_st) return;
    wr(g_obj + O_CUR, &g_st, 8);
    uint32_t one = 1;
    wr(g_obj + O_CHANGE, &one, 4);
    L("game_tune: forced station to GTA6-FM");
}

// ---- ScePadData button bits (from fm_bridge pad_buttons) ----
#define MB_UP    0x10u
#define MB_RIGHT 0x20u
#define MB_DOWN  0x40u
#define MB_LEFT  0x80u
#define MB_L1    0x400u
#define MB_R1    0x800u
#define MB_TRI   0x1000u
#define MB_CIRC  0x2000u
#define MB_CROSS 0x4000u
#define MB_SQR   0x8000u
#define MB_NAV   (MB_UP|MB_DOWN|MB_LEFT|MB_RIGHT|MB_CROSS|MB_CIRC|MB_L1|MB_R1|MB_TRI|MB_SQR)
#define MB_COMBO (MB_R1|MB_DOWN)

/* configurable button combos (modifier + trigger) */
static uint32_t g_btn_menu_mod = MB_R1,  g_btn_menu_trig = MB_DOWN;
static uint32_t g_btn_pause_mod = MB_R1, g_btn_pause_trig = MB_CIRC;
static uint32_t g_btn_next_mod = MB_R1,  g_btn_next_trig = MB_RIGHT;
static uint32_t g_btn_prev_mod = MB_R1,  g_btn_prev_trig = MB_LEFT;

static uint32_t mb_parse(const char *s) {
    uint32_t b = 0;
    while (*s) {
        while (*s == ' ' || *s == '+') s++;
        if (!strncasecmp(s, "UP", 2))         { b |= MB_UP;    s += 2; }
        else if (!strncasecmp(s, "DOWN", 4))   { b |= MB_DOWN;  s += 4; }
        else if (!strncasecmp(s, "LEFT", 4))   { b |= MB_LEFT;  s += 4; }
        else if (!strncasecmp(s, "RIGHT", 5))  { b |= MB_RIGHT; s += 5; }
        else if (!strncasecmp(s, "L1", 2))     { b |= MB_L1;    s += 2; }
        else if (!strncasecmp(s, "R1", 2))     { b |= MB_R1;    s += 2; }
        else if (!strncasecmp(s, "TRIANGLE", 8)) { b |= MB_TRI;   s += 8; }
        else if (!strncasecmp(s, "TRI", 3))    { b |= MB_TRI;   s += 3; }
        else if (!strncasecmp(s, "CIRCLE", 6)) { b |= MB_CIRC;  s += 6; }
        else if (!strncasecmp(s, "CROSS", 5))  { b |= MB_CROSS; s += 5; }
        else if (!strncasecmp(s, "SQUARE", 6)) { b |= MB_SQR;   s += 6; }
        else s++;
    }
    return b;
}

void game_set_button(const char *action, const char *combo) {
    uint32_t bits = mb_parse(combo);
    if (!bits) return;
    uint32_t mod = bits & (MB_L1 | MB_R1);
    uint32_t trig = bits & ~(MB_L1 | MB_R1);
    if (!trig) { trig = mod; mod = 0; }
    if (!strcmp(action, "menu_toggle"))  { g_btn_menu_mod = mod;  g_btn_menu_trig = trig; }
    else if (!strcmp(action, "pause"))   { g_btn_pause_mod = mod; g_btn_pause_trig = trig; }
    else if (!strcmp(action, "next"))    { g_btn_next_mod = mod;  g_btn_next_trig = trig; }
    else if (!strcmp(action, "prev"))    { g_btn_prev_mod = mod;  g_btn_prev_trig = trig; }
}

static uint32_t bridge_pad_read(void);
static uint64_t pad_ms(void);
// ---- configurable next/prev combo (PAD0_HELD) ----

int game_poll_pad(void) {
    if (g_pid < 0) return 0;
    uint32_t h = 0;
    if (rd(g_base + PAD0_HELD, &h, 4)) return 0;
    int nx = (h & 0x2008) == 0x2008;   /* R1(0x8) + Right(0x2000) */
    int pv = (h & 0x8008) == 0x8008;   /* R1(0x8) + Left(0x8000) */
    int was_nx = (g_pad_last & 0x2008) == 0x2008;
    int was_pv = (g_pad_last & 0x8008) == 0x8008;
    g_pad_last = h;
    if (nx && !was_nx) return 1;
    if (pv && !was_pv) return -1;
    return 0;
}

// ---- Menu pad polling ----
// Game internal pad bits (PPSA38500):
#define BT_L2    0x1u
#define BT_R2    0x2u
#define BT_L1    0x4u
#define BT_R1    0x8u
#define BT_SQR   0x10u
#define BT_TRI   0x20u
#define BT_CROSS 0x40u
#define BT_CIRC  0x80u
#define BT_UP    0x1000u
#define BT_RIGHT 0x2000u
#define BT_DOWN  0x4000u
#define BT_LEFT  0x8000u

static uint32_t g_menu_prev;

// Fast pad sampler via physical dmap — avoids kernel_proc_copyout syscall overhead.
// MVFG's altered frame pacing makes PAD0_HELD non-zero for <1ms; a dedicated thread
// polling via dmap at ~200µs catches presses the 16ms game poll misses.
static volatile uint32_t g_pad_latch;
static volatile int      g_fastpad_run;
static pthread_t         g_fastpad_th;
#define BT_ALL (BT_L2|BT_R2|BT_L1|BT_R1|BT_SQR|BT_TRI|BT_CROSS|BT_CIRC|BT_UP|BT_RIGHT|BT_DOWN|BT_LEFT)

static intptr_t          g_pad_dmap;    // dmap + physical addr of PAD0_HELD
static volatile uint32_t g_pad_fprev;
static volatile int g_pad_suppress; // 1 = zero PAD0_HELD every 200µs (menu open)
void game_set_pad_suppress(int on) { g_pad_suppress = on; }
static intptr_t g_pad_dmap2;   /* dmap addr for PAD0_HELD - 0x18 (ScePadData.buttons) */

static void *fastpad_thread(void *arg) {
    (void)arg;
    int dmap_retries = 0;
    if (!g_pad_dmap && g_cr3 && g_dmap && g_base) {
        uint64_t pa = v2p(g_base + PAD0_HELD, 0);
        if (pa != (uint64_t)-1) {
            g_pad_dmap = (intptr_t)(g_dmap + pa);
            L("fastpad: dmap=%#lx", (unsigned long)g_pad_dmap);
        }
        uint64_t pa2 = v2p(g_base + PAD0_HELD - 0x18, 0);
        if (pa2 != (uint64_t)-1)
            g_pad_dmap2 = (intptr_t)(g_dmap + pa2);
    }
    while (g_fastpad_run) {
        if (!g_pad_dmap && dmap_retries < 50 && g_cr3 && g_dmap && g_base) {
            dmap_retries++;
            uint64_t pa = v2p(g_base + PAD0_HELD, 0);
            if (pa != (uint64_t)-1) {
                g_pad_dmap = (intptr_t)(g_dmap + pa);
                L("fastpad: dmap resolved on retry %d: %#lx", dmap_retries, (unsigned long)g_pad_dmap);
                uint64_t pa2 = v2p(g_base + PAD0_HELD - 0x18, 0);
                if (pa2 != (uint64_t)-1)
                    g_pad_dmap2 = (intptr_t)(g_dmap + pa2);
            }
            if (!g_pad_dmap) { usleep(100000); continue; }
        }
        uint32_t h = 0;
        kern_lock();
        if (g_pad_dmap) {
            kernel_copyout(g_pad_dmap, &h, 4);
            if (!h && g_pad_dmap2)
                kernel_copyout(g_pad_dmap2, &h, 4);
        } else if (g_pid >= 0 && g_base) {
            kernel_proc_copyout(g_pid, (intptr_t)(g_base + PAD0_HELD), &h, 4);
        }
        kern_unlock();
        uint32_t rising = (h & BT_ALL) & ~g_pad_fprev;
        if (rising)
            __sync_fetch_and_or(&g_pad_latch, rising);
        g_pad_fprev = h & BT_ALL;
        if (g_pad_suppress && g_pad_dmap) {
            kern_lock();
            if (h & BT_ALL) {
                uint32_t z = h & ~BT_ALL;
                kernel_copyin(&z, g_pad_dmap, 4);
            }
            if (g_pad_dmap2) {
                uint32_t sticks = 0x80808080u;
                kernel_copyin(&sticks, g_pad_dmap2 + 4, 4);
            }
            kern_unlock();
        }
        usleep(200);
    }
    return 0;
}

/* Bridge-mode suppress thread: only zeros PAD0_HELD at ~500Hz, no reads */
static volatile int g_suppress_run;
static pthread_t    g_suppress_th;
static void *pad_suppress_thread(void *arg) {
    (void)arg;
    while (g_suppress_run) {
        if (g_pad_suppress && g_pad_dmap) {
            kern_lock();
            uint32_t z = 0;
            kernel_copyin(&z, g_pad_dmap, 4);
            if (g_pad_dmap2) {
                kernel_copyin(&z, g_pad_dmap2, 4);
                uint32_t sticks = 0x80808080u;
                kernel_copyin(&sticks, g_pad_dmap2 + 4, 4);
            }
            kern_unlock();
        }
        usleep(2000);
    }
    return 0;
}

static void suppress_start(void) {
    if (g_suppress_run) return;
    g_suppress_run = 1;
    pthread_create(&g_suppress_th, 0, pad_suppress_thread, 0);
}

static void fastpad_start(void) {
    if (g_fastpad_run) return;
    g_fastpad_run = 1;
    g_pad_latch = 0;
    g_pad_fprev = 0;
    pthread_create(&g_fastpad_th, 0, fastpad_thread, 0);
}

static void fastpad_stop(void) {
    if (!g_fastpad_run) return;
    g_fastpad_run = 0;
    pthread_join(g_fastpad_th, 0);
}

static uint32_t fastpad_consume(void) {
    return __sync_lock_test_and_set(&g_pad_latch, 0);
}

static uint64_t pad_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)(ts.tv_nsec / 1000000);
}

static int g_bridge_diag_logged;
static int g_bridge_diag_count;
static intptr_t g_bridge_dmap;

static void bridge_dmap_resolve(void) {
    if (g_bridge_dmap || !g_cr3 || !g_dmap || !g_base) return;
    uint64_t pa = v2p(g_base + FM_BRIDGE_OFF, 0);
    if (pa != (uint64_t)-1) {
        g_bridge_dmap = (intptr_t)(g_dmap + pa);
        L("bridge_dmap: resolved %#lx", (unsigned long)g_bridge_dmap);
    }
}

static uint32_t bridge_pad_read(void) {
    uint64_t magic = 0;
    int rc;
    if (g_bridge_dmap) {
        kern_lock();
        rc = kernel_copyout(g_bridge_dmap, &magic, 8);
        kern_unlock();
    } else {
        bridge_dmap_resolve();
        rc = rd(g_base + FM_BRIDGE_OFF, &magic, 8);
    }
    if (magic != FM_BRIDGE_MAGIC) {
        g_bridge_diag_count++;
        if (g_bridge_diag_count <= 1 || (g_bridge_diag_count % 500) == 0) {
            L("bridge_pad_read: FAIL #%d rd=%d magic=%#llx addr=%#llx pid=%d",
              g_bridge_diag_count, rc, (unsigned long long)magic,
              (unsigned long long)(g_base + FM_BRIDGE_OFF), (int)g_pid);
        }
        return 0;
    }
    if (!g_bridge_diag_logged) {
        g_bridge_diag_logged = 1;
        L("bridge_pad_read: OK after %d fails, magic=%#llx dmap=%#lx", g_bridge_diag_count,
          (unsigned long long)magic, (unsigned long)g_bridge_dmap);
        if (!g_mh_menu_off) mh_probe();
        pad_dmap_resolve();
    }
    uint32_t btn = 0;
    if (g_bridge_dmap) {
        kern_lock();
        kernel_copyout(g_bridge_dmap + __builtin_offsetof(struct fm_bridge, pad_buttons), &btn, 4);
        kern_unlock();
    } else {
        rd(g_base + FM_BRIDGE_OFF + __builtin_offsetof(struct fm_bridge, pad_buttons), &btn, 4);
    }
    return btn;
}

uint32_t bridge_pad_read_raw(void) { return bridge_pad_read(); }

uint32_t game_pad_read_direct(void) {
    uint32_t h = 0;
    if (g_pad_dmap) {
        kern_lock();
        kernel_copyout(g_pad_dmap, &h, 4);
        kern_unlock();
    } else if (g_pad_dmap2) {
        kern_lock();
        kernel_copyout(g_pad_dmap2, &h, 4);
        kern_unlock();
    } else if (g_pid >= 0 && g_base) {
        rd(g_base + PAD0_HELD, &h, 4);
    }
    /* convert BT_ (ScePad) to MB_ (bridge) format */
    uint32_t mb = 0;
    if (h & BT_UP)    mb |= MB_UP;
    if (h & BT_RIGHT) mb |= MB_RIGHT;
    if (h & BT_DOWN)  mb |= MB_DOWN;
    if (h & BT_LEFT)  mb |= MB_LEFT;
    if (h & BT_CROSS) mb |= MB_CROSS;
    if (h & BT_CIRC)  mb |= MB_CIRC;
    if (h & BT_TRI)   mb |= MB_TRI;
    if (h & BT_SQR)   mb |= MB_SQR;
    if (h & BT_L1)    mb |= MB_L1;
    if (h & BT_R1)    mb |= MB_R1;
    return mb;
}

static void pad_dmap_resolve(void) {
    if (g_pad_dmap || !g_cr3 || !g_dmap || !g_base) return;
    uint64_t pa = v2p(g_base + PAD0_HELD, 0);
    if (pa != (uint64_t)-1) {
        g_pad_dmap = (intptr_t)(g_dmap + pa);
        L("pad_dmap: resolved %#lx", (unsigned long)g_pad_dmap);
    }
}

int game_has_bridge(void) { return g_mvfg_detected; }

int game_wait_bridge(void) {
    if (!g_mvfg_detected) return 0;
    L("game: waiting for MVFG bridge (checking worker log)...");
    for (int i = 0; i < 120; i++) {
        FILE *f = fopen("/data/ps5-framegen-logs/ps5-worker.txt", "r");
        if (f) {
            char line[256];
            int found = 0;
            while (fgets(line, sizeof line, f))
                if (strstr(line, "fm_bridge at")) { found = 1; break; }
            fclose(f);
            if (found) {
                L("game: MVFG bridge log found after %d.%ds, sleeping 3s for init settle",
                  i / 2, (i % 2) * 5);
                sleep(3);
                return 0;
            }
        }
        usleep(500000);
    }
    L("game: MVFG bridge not ready after 60s — proceeding without bridge");
    return -1;
}
void game_kern_lock(void)   { kern_lock(); }
void game_kern_unlock(void) { kern_unlock(); }

int game_dmap_write(uint64_t va, void *buf, size_t len) {
    if (!g_cr3 || !g_dmap) return -1;
    uint8_t *p = buf;
    while (len) {
        kern_lock();
        uint64_t lim = 0, pa = v2p(va, &lim);
        if (pa == (uint64_t)-1) { kern_unlock(); return -1; }
        size_t c = (size_t)(lim - pa);
        if (c > len) c = len;
        if (!c || lim <= pa) { kern_unlock(); return -1; }
        int r = kernel_copyin(p, (intptr_t)(g_dmap + pa), c);
        kern_unlock();
        if (r) return -1;
        va += c; p += c; len -= c;
    }
    return 0;
}

int game_menu_poll(int menu_open) {
    if (g_pid < 0) return GMENU_NONE;

    static uint64_t g_toggle_t;
    static uint64_t g_menu_grace;
    static uint64_t g_combo_start;
    uint64_t now = pad_ms();

    if (g_mvfg_detected) {
        uint32_t raw = bridge_pad_read();
        uint32_t btn = raw & MB_NAV;
        uint32_t edges = btn & ~g_menu_prev;
        static int g_poll_dbg;
        g_poll_dbg++;
        if (g_poll_dbg <= 2 || (g_poll_dbg % 5000) == 0)
            L("poll: raw=%#x btn=%#x edges=%#x n=%d", raw, btn, edges, g_poll_dbg);

        uint32_t mvfg_open = 0;
        if (g_bridge_dmap) {
            kern_lock();
            kernel_copyout(g_bridge_dmap + __builtin_offsetof(struct fm_bridge, mvfg_menu_open), &mvfg_open, 4);
            kern_unlock();
        } else {
            rd(g_base + FM_BRIDGE_OFF + __builtin_offsetof(struct fm_bridge, mvfg_menu_open), &mvfg_open, 4);
        }

        /* menu toggle — configurable combo, edge or held >250ms */
        int mt_all = g_btn_menu_mod | g_btn_menu_trig;
        int combo_held = (btn & mt_all) == mt_all;
        /* L1 guard: if the combo doesn't use L1, reject when L1 is also held */
        int l1_block = !(g_btn_menu_mod & MB_L1) && (btn & MB_L1);
        if (combo_held && !l1_block) {
            if (!g_combo_start) g_combo_start = now;
        } else {
            g_combo_start = 0;
        }
        int combo_edge = (edges & g_btn_menu_trig) && (!g_btn_menu_mod || (btn & g_btn_menu_mod));
        int combo_long = combo_held && g_combo_start && (now - g_combo_start >= 250);
        if (!mvfg_open && !l1_block && (combo_edge || combo_long) && now - g_toggle_t >= 500) {
            g_toggle_t = now;
            g_combo_start = 0;
            g_menu_grace = 0;
            g_menu_prev = btn;
            return GMENU_TOGGLE;
        }

        /* quick pause — configurable combo, outside menu only */
        if (!menu_open && !mvfg_open && g_btn_pause_trig) {
            int qp_edge = (edges & g_btn_pause_trig) && (!g_btn_pause_mod || (btn & g_btn_pause_mod));
            if (qp_edge && now - g_toggle_t >= 500) {
                g_toggle_t = now;
                g_menu_prev = btn;
                return GMENU_QUICK_PAUSE;
            }
        }

        /* Tell MVFG whether FM's menu is showing so it suppresses game pad */
        {
            static int prev_fm_open = -1;
            int cur = menu_open ? 1 : 0;
            if (cur != prev_fm_open) {
                uint32_t val = cur;
                int wrc;
                if (g_bridge_dmap) {
                    kern_lock();
                    wrc = kernel_copyin(&val, g_bridge_dmap + __builtin_offsetof(struct fm_bridge, fm_menu_open), 4);
                    kern_unlock();
                } else {
                    wrc = wr(g_base + FM_BRIDGE_OFF + __builtin_offsetof(struct fm_bridge, fm_menu_open), &val, 4);
                }
                L("fm_menu_open -> %d (wr=%d)", cur, wrc);
                prev_fm_open = cur;
            }
        }

        /* Diagnostic: read PAD0_HELD + bridge fm_menu_open readback while menu open */
        {
            static uint64_t last_diag;
            if (menu_open && now - last_diag >= 500) {
                last_diag = now;
                uint32_t pad0 = 0xDEAD, fmo_rb = 0xDEAD, masked_cnt = 0;
                if (g_pad_dmap) {
                    kern_lock();
                    kernel_copyout(g_pad_dmap, &pad0, 4);
                    kern_unlock();
                }
                if (g_bridge_dmap) {
                    kern_lock();
                    kernel_copyout(g_bridge_dmap + __builtin_offsetof(struct fm_bridge, fm_menu_open), &fmo_rb, 4);
                    kern_unlock();
                }
                L("DIAG: menu=%d PAD0=%#x fmo_readback=%u btn=%#x", menu_open, pad0, fmo_rb, raw);
            }
        }

        if (menu_open) {
            if (!g_menu_grace) g_menu_grace = now;
            static uint64_t last_menu_ev;
            int ev = GMENU_NONE;
            if (now - g_menu_grace > 200 && now - last_menu_ev > 120) {
                if (edges & MB_CIRC)       ev = GMENU_CIRCLE;
                else if (edges & MB_UP)    ev = GMENU_UP;
                else if (edges & MB_DOWN)  ev = GMENU_DOWN;
                else if (edges & MB_RIGHT) ev = GMENU_RIGHT;
                else if (edges & MB_LEFT)  ev = GMENU_LEFT;
                else if (edges & MB_CROSS) ev = GMENU_CROSS;
                else if (edges & MB_L1)    ev = GMENU_L1;
                else if (edges & MB_R1)    ev = GMENU_R1;
                else if (edges & MB_TRI)   ev = GMENU_TRIANGLE;
                else if (edges & MB_SQR)   ev = GMENU_SQUARE;
                if (ev) last_menu_ev = now;
            }
            g_menu_prev = btn;
            return ev;
        }

        g_menu_prev = btn;
        return GMENU_NONE;
    }

    /* Legacy path: fastpad latch from PAD0_HELD (non-MVFG) */
    if (!g_fastpad_run) fastpad_start();

    g_pad_suppress = menu_open ? 1 : 0;

    #define BT_NAV (BT_UP|BT_DOWN|BT_LEFT|BT_RIGHT|BT_CROSS|BT_CIRC|BT_L1|BT_R1|BT_TRI|BT_SQR)
    uint32_t latched = g_fastpad_run ? fastpad_consume() : 0;
    uint32_t h = 0;
    rd(g_base + PAD0_HELD, &h, 4);
    uint32_t btn = (h | latched) & BT_NAV;
    uint32_t edges = btn & ~g_menu_prev;

    /* L1+Right toggle (legacy combo) */
    if ((edges & BT_RIGHT) && (btn & BT_L1) && now - g_toggle_t >= 2000) {
        g_toggle_t = now;
        g_menu_grace = 0;
        g_menu_prev = btn;
        return GMENU_TOGGLE;
    }

    if (menu_open) {
        if (!g_menu_grace) g_menu_grace = now;
        static uint64_t last_menu_ev;
        int ev = GMENU_NONE;
        if (now - g_menu_grace > 800 && now - last_menu_ev > 300) {
            if (edges & BT_CIRC)       ev = GMENU_CIRCLE;
            else if (edges & BT_UP)    ev = GMENU_UP;
            else if (edges & BT_DOWN)  ev = GMENU_DOWN;
            else if (edges & BT_RIGHT) ev = GMENU_RIGHT;
            else if (edges & BT_LEFT)  ev = GMENU_LEFT;
            else if (edges & BT_CROSS) ev = GMENU_CROSS;
            else if (edges & BT_L1)   ev = GMENU_L1;
            else if (edges & BT_R1)   ev = GMENU_R1;
            else if (edges & BT_TRI)  ev = GMENU_TRIANGLE;
            else if (edges & BT_SQR)  ev = GMENU_SQUARE;
            if (ev) last_menu_ev = now;
        }
        g_menu_prev = btn;
        return ev;
    }

    g_menu_prev = btn;
    return GMENU_NONE;
}

// ---- Re-add detection: returns 1 if Custom was removed from the list ----

int game_check_readd(void) {
    if (g_pid < 0 || !g_obj) return 0;
    uint64_t obj = rq(g_base + OBJ_RVA);
    if (!obj) return 0;
    g_obj = obj;
    uint32_t count = rdw(obj + O_COUNT), wheel = rdw(obj + O_WHEEL);
    if (count < 1 || count > 255) return 0;
    static uint64_t list[256];
    if (rd(obj + O_LIST, list, 8ull * count)) return 0;
    for (uint32_t i = 0; i < count; i++)
        if (list[i] == g_clone) return 0;
    if (count == 141 && wheel == 22) {
        L("game: radio list rebuilt without Custom, re-adding");
        return 1;
    }
    return 0;
}

// ---- wheel icon: The Vault's icon texture holds the album art ----
// The icon of a UI key (VI-Patch notes, game 0x2917FA0, read only): bucket [0xE379C10 + (key & 0xFFF) * 8], count u16
// [0xE377C00 + (key & 0xFFF) * 2], u64 entries whose low 41 bits == key >> 23; object = [[0xE376C00 + page * 8]] + off
// (page = bits 41..48, off = bits 49..63 * 8); slot = [0xE76F230] + (u16 [object + 6] << 4), +0 = texture.
// The Vault's texture: vtable RVA 0xA398C50, +0x38 u16 w/h 256x256, +0x3F format 0x62 (BC7), +0x18 pixel memory,
// 64 KB of BC7 blocks in the GPU's tiled order (wheel_art.c swz). The UI row's icon exists once the wheel drew it.
#define IC_SZ       65536
#define IC_ORIG     "/data/gta6-fm/vault_icon.bin"   // the game's own Vault icon pixels (restored when the player stops)
static uint8_t g_ic_orig[IC_SZ], g_ic_ours[IC_SZ];
static int g_ic_have_orig, g_ic_on;
static uint64_t g_ic_mem;

static uint64_t icon_tex(void) {
    if (g_pid < 0 || !g_obj) return 0;
    uint64_t tab = rq(g_obj + O_TAB), key = 0; uint16_t cnt = 0; rd(g_obj + O_TAB_CNT, &cnt, 2);
    for (int i = 0; tab && i < cnt && i < 64; i++) if (rdw(tab + (uint64_t)i * 0x18) == VAULT_HASH) key = rq(tab + (uint64_t)i * 0x18 + 8);
    if (!key) return 0;
    uint32_t lo = (uint32_t)(key & 0xFFF);
    uint64_t bucket = rq(g_base + 0xE379C10u + lo * 8ull), ent = 0; uint16_t n = 0; rd(g_base + 0xE377C00u + lo * 2ull, &n, 2);
    for (int i = 0; bucket && i < n && i < 512; i++) { uint64_t e = rq(bucket + i * 8ull); if ((e & ((1ull << 41) - 1)) == (key >> 23)) { ent = e; break; } }
    if (!ent) return 0;
    uint64_t pg = rq(g_base + 0xE376C00u + ((ent >> 41) & 0xFF) * 8); if (!pg) return 0;
    uint64_t o = rq(pg) + (ent >> 49) * 8; uint16_t idx = 0;
    if (rd(o + 6, &idx, 2)) return 0;
    uint64_t sl = rq(g_base + 0xE76F230u); if (!sl) return 0;
    uint64_t tex = rq(sl + ((uint64_t)idx << 4));
    uint16_t wh[2] = {0}; uint8_t fmt = 0;
    if (!tex || rq(tex) != g_base + 0xA398C50u || rd(tex + 0x38, wh, 4) || rd(tex + 0x3F, &fmt, 1) || wh[0] != 256 || wh[1] != 256 || fmt != 0x62) return 0;
    return tex;
}

// every ~1 s and after a new picture: follow the texture (the game may reload it) and keep ours in it
void game_icon_tick(void) {
    uint64_t tex = icon_tex(), mem = tex ? rq(tex + 0x18) : 0;
    if (!mem || mem < 0x10000000000ull) return;
    static uint8_t cur[IC_SZ];
    if (mem != g_ic_mem) {
        if (rd(mem, cur, IC_SZ)) return;
        if (!g_ic_have_orig) {                  // the game's own picture: kept on disk so a later run restores the real one
            FILE *fo = fopen(IC_ORIG, "rb");
            if (fo && fread(g_ic_orig, 1, IC_SZ, fo) == IC_SZ) g_ic_have_orig = 1;
            if (fo) fclose(fo);
            if (!g_ic_have_orig && !(g_ic_on && !memcmp(cur, g_ic_ours, IC_SZ))) {
                memcpy(g_ic_orig, cur, IC_SZ); g_ic_have_orig = 1;
                if ((fo = fopen(IC_ORIG, "wb"))) { fwrite(g_ic_orig, 1, IC_SZ, fo); fclose(fo); }
            }
        }
        L("icon: The Vault icon texture %llx pixels %llx", (unsigned long long)tex, (unsigned long long)mem);
        g_ic_mem = mem;
        if (g_ic_on) { L("icon: cover in rc %d", wr(mem, g_ic_ours, IC_SZ)); }
        return;
    }
    if (!g_ic_on) return;
    uint8_t a[16], b[16];                          // first and a middle block still ours? else the game rewrote it
    if (rd(mem, a, 16) || rd(mem + IC_SZ / 2 + 512, b, 16)) return;
    if (memcmp(a, g_ic_ours, 16) || memcmp(b, g_ic_ours + IC_SZ / 2 + 512, 16)) L("icon: cover back in rc %d", wr(mem, g_ic_ours, IC_SZ));
}

// bc7 = 64 KB BC7 256x256 picture, NULL = The Vault's own icon again
void game_icon_set(const uint8_t *bc7) {
    if (bc7) { memcpy(g_ic_ours, bc7, IC_SZ); g_ic_on = 1; }
    else g_ic_on = 0;
    if (g_ic_mem && (bc7 || g_ic_have_orig)) {
        uint64_t tex = icon_tex(), mem = tex ? rq(tex + 0x18) : 0;
        if (mem == g_ic_mem) wr(mem, bc7 ? g_ic_ours : g_ic_orig, IC_SZ);
        else g_ic_mem = 0;                         // moved: tick finds it again
    }
    game_icon_tick();
}

// ---- wheel buttons on the GTA6-FM station (ported from VI-Patch's rc_pad; wheel-open check by lowbit, VI-Patch PRs #122 / #174) ----
// Radio wheel open = slow-time bit 0x04 of [0xADB71AC] (also the weapon wheel / abilities), game not paused
// ([0xADB71AD] == 0), AND the radio wheel script's station callback is registered on the radio object: list at
// radio +0xD88 {u32 capacity, u32 count, u64 entries}, entry {vtable 0xA2EE5A8, +8 i32 kind 1, +0xC thread,
// +0x10 function handle, +0x14 id}; the handle resolves (script heaps 0xABC28B8) to a delegate (type 0xA2AD150) with
// function reference 0x0010A92E. Pad 0 held word [0xE063660]: R2 0x2, L2 0x1, L3 0x200. Read only.
#define WP_TIMEFLAGS  0xADB71ACu
#define WP_CALLBACKS  0xD88u
#define WP_CB_VT      0xA2EE5A8u
#define WP_CB_FN      0x0010A92Eu
#define WP_HEAPS      0xABC28B8u
#define WP_DELEGATE   0xA2AD150u
static uint32_t g_wp_cb;   // the wheel's callback id while it is open
static uint32_t wp_function(uint32_t h) {
    uint64_t ctx[3] = {0}, slot = 0, d[4] = {0}; uint32_t heap = 0, idx = (h >> 4) & 0xFFFF;
    struct { uint64_t base; uint32_t cap, stride; } t = {0};
    if (!(h & 0x80000000u) || rd(g_base + WP_HEAPS, ctx, sizeof ctx)) return 0;
    for (int i = 0; i < 3; i++) {
        if (!ctx[i] || rd(ctx[i] + 0x17E8, &heap, 4) || heap != ((h >> 28) & 7)) continue;
        if (rd(ctx[i] + 0x15A8 + (h & 0xF) * 0x40ull, &t, sizeof t) || !t.base || t.stride != 8 || idx >= t.cap ||
            rd(t.base + idx * 8ull, &slot, 8)) return 0;
        slot &= 0x00FFFFFFFFFFFFFFull;
        if (!slot || rd(slot, d, sizeof d) || d[1] != g_base + WP_DELEGATE || d[2]) return 0;
        return (uint32_t)d[3];
    }
    return 0;
}
static int wp_radio_wheel_open(uint64_t ro) {
    struct { uint32_t cap, count; uint64_t arr; } l = {0};
    struct { uint64_t vt; int32_t kind; uint32_t thread, fn, id; } e;
    uint64_t ent[16];
    if (rd(ro + WP_CALLBACKS, &l, sizeof l) || !l.count || l.count > 16 || l.count > l.cap || !l.arr || rd(l.arr, ent, l.count * 8ull)) return 0;
    for (uint32_t i = 0; i < l.count; i++) {
        if (!ent[i] || rd(ent[i], &e, sizeof e) || e.vt != g_base + WP_CB_VT || e.kind != 1 || !e.id) continue;
        if (e.id == g_wp_cb) return 1;
        if (wp_function(e.fn) == WP_CB_FN) { g_wp_cb = e.id; return 1; }
    }
    return 0;
}
static int wp_highlight_on_station(void);
static int wp_wheel_on_station(void) {
    uint8_t tf[2] = {0}, on = 0; uint64_t cur = 0, em = 0;
    if (!g_st || !g_obj || rd(g_base + WP_TIMEFLAGS, tf, 2) || !(tf[0] & 0x04) || tf[1] || !wp_radio_wheel_open(g_obj)) { g_wp_cb = 0; return 0; }
    if (rd(g_obj + O_CUR, &cur, 8) || rd(g_obj + 0xF90, &em, 8) || rd(g_obj + O_RADIO_ON, &on, 1)) return 0;
    if (cur) return cur == g_st && on == 1 && em;
    return wp_highlight_on_station();   // a stationary radio: the car radio has no station, the wheel's highlight says
}
static double wp_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }

// every ~50 ms: 1 = next (R2), -1 = previous (L2), 2 = shuffle toggle (L3), all only with the wheel open on the station.
// A trigger press = held 2 polls or a quick tap (1 poll, released); after a skip both triggers up 150 ms + 400 ms gap.
int game_wheel_pad(void) {
    if (g_pid < 0 || !g_st) return 0;
    uint32_t h = 0;
    if (rd(g_base + PAD0_HELD, &h, 4)) return 0;
    static uint32_t last, trig; static int trig_n, trig_done, trig_in; static double seen, lock, up;
    double now = wp_now();
    int open = wp_wheel_on_station();
    if (open) seen = now;
    int in_wheel = seen > 0 && now - seen <= 0.3;
    int r = 0;
    if (in_wheel && (h & 0x200) && !(last & 0x200)) r = 2;
    uint32_t t = h & 3; int fire = 0; uint32_t which = 0;
    if (t == 1 || t == 2) {
        if (t == trig) trig_n++; else { trig = t; trig_n = 1; trig_in = open; }
        up = 0;
        if (trig_n == 2 && !trig_done) { fire = 1; which = t; }
    } else {
        if (!t && trig && trig_n == 1 && !trig_done) { fire = 1; which = trig; }
        if (!t) { if (up == 0) up = now; if (now - up >= 0.15) trig_done = 0; } else up = 0;
        trig = 0; trig_n = 0;
    }
    if (fire && now >= lock && trig_in) { r = which == 2 ? 1 : -1; lock = now + 0.4; trig_done = 1; }
    last = h;
    return r;
}

// ---- live label: rebuild the open wheel's label after a song change (VI-Patch lv_tick mode 2; method from lowbit's
// viradio, VI-Patch PR #122 label_refresh, with VI-Patch's safety checks). The wheel builds a station's label only on a selection
// event for listener 0x2C790E9C in the queued script event manager [0xE7688E0] (+0x30 bucket count low 28 bits, +0x38
// buckets of 0x210 B: 16 control bytes + 16 entries {u64 key, u32 cap, u32 count, u32 head, u32 tail, u64 ring of 24-B
// events}). Event {u32 0x984750E7, u32 index in radio +0x40, u64 list (copied from the wheel's own last event), u32 0,
// u32 7}. One "focus the station it already shows" event = the label is built again, no hop.
#define LV_EVENTS 0xE7688E0u
#define LV_LISTEN 0x2C790E9Cu
#define LV_SELECT 0x984750E7u
#define LV_LIST   0x25F3C684u
typedef struct { uint64_t key; uint32_t cap, count, head, tail; uint64_t ring; } lv_q;
typedef struct { uint32_t id, index; uint64_t list; uint32_t zero, arg; } lv_ev;
static struct { int req, stage, fails, off; double req_t, open_t, pad_t, q_t, last, t; uint32_t pad_last, q_head, q_cap, head0;
                uint64_t entry; } g_lv;

static void game_station_label_changed(void) { g_lv.req = 1; g_lv.req_t = wp_now(); }

static uint64_t lv_queue(lv_q *q) {
    uint64_t mgr = rq(g_base + LV_EVENTS), tab = mgr ? rq(mgr + 0x38) : 0; uint32_t n = mgr ? rdw(mgr + 0x30) & 0xFFFFFFF : 0;
    if (!tab) return 0;
    static uint8_t bk[0x210];
    for (uint32_t b = 0; b < n && b < 64; b++) {
        if (rd(tab + b * 0x210ull, bk, sizeof bk)) return 0;
        for (int s = 0; s < 16; s++) {
            memcpy(q, bk + 0x10 + s * 0x20, sizeof *q);
            if (bk[s] < 0x80 && (uint32_t)q->key == LV_LISTEN)
                return q->cap && q->cap <= 64 && q->ring && q->head < q->cap && q->tail < q->cap && q->count <= q->cap ? tab + b * 0x210ull + 0x10 + s * 0x20ull : 0;
        }
    }
    return 0;
}
static int lv_last_sel(const lv_q *q, lv_ev *out) {           // newest station selection in the ring
    for (uint32_t k = 1; k <= q->cap; k++) {
        lv_ev e; if (rd(q->ring + (uint64_t)((q->tail + q->cap - k) % q->cap) * sizeof e, &e, sizeof e)) return -1;
        if (e.id == LV_SELECT && (uint32_t)e.list == LV_LIST) { *out = e; return 0; }
    }
    return -1;
}
// the wheel's newest selection event is on our station (stationary radios: radio +0xF68 stays 0 while their wheel is open)
static int wp_highlight_on_station(void) {
    lv_q q; lv_ev e; static uint64_t st[64];
    uint32_t wheel = rdw(g_obj + O_WHEEL);
    if (!lv_queue(&q) || lv_last_sel(&q, &e) || wheel < 2 || wheel > 64 || e.index >= wheel || rd(g_obj + O_LIST, st, wheel * 8ull)) return 0;
    return st[e.index] == g_st;
}
// one event into the EMPTY queue at head (= tail): 0 = in, -1 = nothing written, -2 = the wheel pushed too
static int lv_put(uint64_t e0, const lv_ev *ev, uint32_t head, uint32_t cap) {
    lv_q q; uint64_t e = lv_queue(&q);
    if (!e || e != e0 || q.count || q.head != head || q.tail != head || q.cap != cap) return -1;
    uint64_t slot = q.ring + (uint64_t)head * sizeof *ev; uint32_t one = 1, nt = (head + 1) % cap; lv_ev chk;
    if (wr(slot, ev, sizeof *ev)) return -1;                    // slot first: the dispatcher reads it only once count = 1
    if (lv_queue(&q) != e || q.count || q.head != head || q.tail != head) return -1;
    if (wr(e + 0x14, &nt, 4) || wr(e + 0xC, &one, 4)) return -2;   // tail + 1, count 1: like the game's push
    if (lv_queue(&q) != e || rd(slot, &chk, sizeof chk) || memcmp(&chk, ev, sizeof chk)) return -2;
    return (q.count == 1 && q.head == head) || (!q.count && q.head == nt) ? 0 : -2;
}
static int lv_retract(uint32_t head) {                         // our pending event out again (count 1 -> 0, tail back)
    lv_q q; uint32_t zero = 0;
    if (lv_queue(&q) != g_lv.entry || q.count != 1 || q.head != head) return -1;
    wr(g_lv.entry + 0xC, &zero, 4); wr(g_lv.entry + 0x14, &head, 4);
    return lv_queue(&q) == g_lv.entry && !q.count && q.head == head && q.tail == head ? 0 : -1;
}
static void lv_fail(const char *why) {
    L("live label: %s", why);
    g_lv.stage = 0;
    if (++g_lv.fails >= 2 && !g_lv.off) { g_lv.off = 1; L("live label: off for this game (2 failures)"); }
}
// every ~50 ms, station mode only
void game_station_live_tick(void) {
    if (g_pid < 0 || !g_st || !g_obj || g_lv.off) { g_lv.req = 0; return; }
    double now = wp_now();
    int open = wp_wheel_on_station();
    if (!open) g_lv.open_t = now;
    uint32_t h = 0; int idle = 0;
    if (!rd(g_base + PAD0_HELD, &h, 4)) { if (h != g_lv.pad_last || (h & 3)) { g_lv.pad_last = h; g_lv.pad_t = now; } idle = now - g_lv.pad_t >= 0.15; }
    lv_q q; uint64_t e = lv_queue(&q);
    if (!e || q.count || q.head != g_lv.q_head || q.cap != g_lv.q_cap) { g_lv.q_t = now; if (e) { g_lv.q_head = q.head; g_lv.q_cap = q.cap; } }
    if (g_lv.stage == 0) {
        if (!g_lv.req) return;
        if (now - g_lv.req_t > 5 || (!open && now - g_lv.req_t > 0.6)) { g_lv.req = 0; return; }   // not shown: built fresh next view
        if (!open || now - g_lv.open_t < 0.15 || !idle || !e || q.head != q.tail || now - g_lv.q_t < 0.15 || now - g_lv.last < 0.6) return;
        uint32_t wheel = rdw(g_obj + O_WHEEL); static uint64_t st[64]; int idx = -1; lv_ev last;
        if (wheel < 2 || wheel > 64 || rd(g_obj + O_LIST, st, wheel * 8ull)) { g_lv.req = 0; return; }
        for (uint32_t i = 0; i < wheel; i++) if (st[i] == g_st) idx = (int)i;
        g_lv.req = 0;
        if (idx < 0 || lv_last_sel(&q, &last) || last.index != (uint32_t)idx) return;   // highlight not on our station
        lv_ev ev = { LV_SELECT, (uint32_t)idx, last.list, 0, 7 };
        g_lv.entry = e; g_lv.head0 = q.head; g_lv.last = now; g_lv.t = now;
        int r = lv_put(e, &ev, q.head, q.cap);
        if (r == -1) return;                                   // queue moved: nothing written
        if (r == -2) { L("live label: the wheel pushed during the write: its event stands"); return; }
        g_lv.stage = 1;
        return;
    }
    // stage 1: our event pending or served
    if (!e || e != g_lv.entry) { lv_fail("queue moved: stopped"); return; }
    uint32_t h1 = (g_lv.head0 + 1) % q.cap;
    if (!q.count && q.head == h1) { g_lv.stage = 0; g_lv.fails = 0; L("live label: label rebuilt (%.0f ms)", (now - g_lv.t) * 1000); return; }
    if (!(q.count == 1 && q.head == g_lv.head0)) { g_lv.stage = 0; L("live label: the wheel moved: its choice stands"); return; }
    if (now - g_lv.t > 2) { if (!lv_retract(g_lv.head0)) lv_fail("event not served in 2 s: taken back out"); else lv_fail("event not served in 2 s"); }
}
