// GTA VI game integration for GTA6-FM: vehicle detection, radio wheel injection,
// silent cave, radio-off cave, name capture, now-playing in wheel, L3+Dpad combos,
// radio list re-add.  Ported from VI-Patch radiocustom.c + vi_radio.c + vipatch.c
// (PPSA38500 v01.002.001 / v01.002.002).
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <netinet/in.h>
#include <ps5/kernel.h>
#include "game.h"
#include "offcave.h"
#include "skipcave.h"

#define TITLE       "PPSA38500"
#define PAGE_RVA    0xE7C6000u
#define PAGE_RVA_ALT 0xE7C3000u   // alternate clone location when MVFG occupies PAGE_RVA
#define MVFG_MAGIC  0x6765526d36415447ull  // "GTA6mReg" — MVFG reg_shared signature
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
static uint32_t g_pad_last;

int sceKernelGetAppInfo(int pid, void *info);

static void game_ui_entry(void);
static void game_cap_install(void);

// Coexistence: detected state of other payloads
static int g_vipatch_detected;    // 1 = VI-Patch is running
static int g_mvfg_detected;       // 1 = MVFG is running (owns BSS 0xE7C6000+ and caves)
static int g_ext_custom;          // 1 = Custom station was added by another payload
static int g_ext_caves;           // 1 = caves already installed by another payload

// ---- helpers ----

static int rd(uint64_t a, void *v, size_t n) { return kernel_proc_copyout(g_pid, (intptr_t)a, v, n); }
static int wr(uint64_t a, const void *v, size_t n) {
    if (kernel_proc_copyin(g_pid, (void *)v, (intptr_t)a, n)) return -1;
    return 0;
}
static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
static uint32_t rdw(uint64_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }
static int grd(uint64_t va, void *dst, size_t n) { return g_pid >= 0 && kernel_proc_copyout(g_pid, (intptr_t)va, dst, n) == 0; }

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
    if (stat("/data/ps5-fg-mvfg", &sb) == 0 && (sb.st_mode & S_IFDIR)) {
        g_mvfg_detected = 1;
        L("game: MVFG detected (/data/ps5-fg-mvfg exists), will hijack station in-place");
    }

    L("game: GTA VI pid %d, eboot base 0x%llx, clone at 0x%llx",
      (int)g_pid, (unsigned long long)g_base, (unsigned long long)g_clone);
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

    // MVFG mode: hijack the template station in-place (game heap, safe from MVFG)
    // instead of cloning to BSS which MVFG overwrites
    if (g_mvfg_detected && in_list < 0) {
        uint32_t h = joaat("VIP_RADIO_CUSTOM");
        wr(asset + 8, &h, 4);
        if (alen > 0x48) { uint32_t z = 0; wr(asset + 0x3c, &z, 4); }
        { uint32_t z = 0; wr(asset + 0x38, &z, 4); }
        { uint32_t m1 = 0xFFFFFFFFu; wr(tpl + 0x624, &m1, 4); }
        g_clone = tpl;
        L("game_add: MVFG mode — hijacked station at index %d (%llx) as Custom, hash %08x",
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

    if (prw(g_base + CAP_CAVE, cur, sizeof cur, 0)) { L("game_cap: cave area unreadable"); return; }
    for (size_t i = 0; i < sizeof cur; i++) if (cur[i] && cur[i] != cave[i]) { L("game_cap: cave area not free"); return; }

    static const uint8_t z[0x80];
    if (prw(g_base + CAP_RES, (void *)z, sizeof z, 1)) { L("game_cap: CAP_RES zero failed"); return; }
    if (prw(g_base + CAP_CAVE, cave, sizeof cave, 1)) { L("game_cap: cave write failed"); return; }

    if (standalone) {
        uint8_t tramp[13];
        memcpy(tramp, site, 8);
        if (site[0] == 0xe8 || site[0] == 0xe9) {
            int32_t orig_off; memcpy(&orig_off, site + 1, 4);
            int32_t adj = (int32_t)(CAP_SITE - CAP_CAVE - 179);
            int32_t new_off = orig_off + adj;
            memcpy(tramp + 1, &new_off, 4);
        }
        tramp[8] = 0xe9;
        int32_t back = (int32_t)((CAP_SITE + 8) - (CAP_CAVE + 179 + 8 + 5));
        memcpy(tramp + 9, &back, 4);
        if (prw(g_base + CAP_CAVE + 179, tramp, 13, 1)) { L("game_cap: trampoline write failed"); return; }

        uint8_t jmp[8];
        jmp[0] = 0xe9;
        int32_t fwd = (int32_t)(CAP_CAVE - (CAP_SITE + 5));
        memcpy(jmp + 1, &fwd, 4);
        jmp[5] = 0x90; jmp[6] = 0x90; jmp[7] = 0x90;
        if (prw(g_base + CAP_SITE, jmp, 8, 1)) { L("game_cap: site hook write failed"); return; }
    } else {
        if (prw(g_base + CAP_SITE, (void *)(uint8_t[]){ 0xe9, 0xbb, 0x02, 0x00, 0x07, 0x90, 0x90, 0x90 }, 8, 1)) {
            L("game_cap: capture install write failed");
            prw(g_base + CAP_SITE, (void *)CAP_SITE_PAY, 8, 1);
            return;
        }
    }

    g_cap_installed = 1;
    g_cap_standalone = standalone;
    L("game_cap: name capture installed (%s)", standalone ? "standalone" : "chained");
}

static void game_cap_poll(void) {
    if (g_cap_installed != 1) return;
    uint32_t hits = 0; uint64_t obj = 0;
    if (prw(g_base + CAP_RES + 8, &hits, 4, 0) || !hits) return;
    prw(g_base + CAP_RES, &obj, 8, 0);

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

    const char *text = (title && title[0]) ? title : "Custom";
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

// ---- R1 + D-pad combos: returns 1 for next, -1 for prev, 0 for nothing ----

int game_poll_pad(void) {
    if (g_pid < 0) return 0;
    uint32_t h = 0;
    if (rd(g_base + PAD0_HELD, &h, 4)) return 0;
    int nx = (h & 0x2008) == 0x2008, pv = (h & 0x8008) == 0x8008;
    int was_nx = (g_pad_last & 0x2008) == 0x2008, was_pv = (g_pad_last & 0x8008) == 0x8008;
    g_pad_last = h;
    if (nx && !was_nx) return 1;
    if (pv && !was_pv) return -1;
    return 0;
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
