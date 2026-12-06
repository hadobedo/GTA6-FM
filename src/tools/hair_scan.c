// hair_scan.c — Walk ped structure to find hair/head drawables.
// Dumps ped component pointers, watches for changes at the barber shop.
// Build: see Makefile target hair_scan.elf
// Usage: load on PS5 while in GTA VI, go to barber, change hair style.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#define TITLE       "PPSA38500"
#define BASE        0x400000ull

// Known ped pointer (player ped)
#define RVA_PED     0xDCDBCB0u

// ECS layout
#define RVA_ECS_STR  0xDCECE4Cu
#define RVA_ECS_WRD  0xDCECE58u
#define RVA_ECS_TBL  0xDCECE68u

// Scan config
#define SNAP_SIZE    0x800       // bytes to snapshot around ped
#define WALK_DEPTH   3           // pointer chase depth
#define MAX_PTRS     64          // max pointers to track per level
#define SCAN_INTERVAL_US 500000  // 0.5s between scans
#define LOG_FILE     "/data/hair_scan.log"
#define KILL_FILE    "/data/hair_scan.stop"

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;

static int should_stop(void) {
    return access(KILL_FILE, F_OK) == 0;
}

static volatile int g_kern_lock;
static inline void klock(void)   { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
static inline void kunlock(void) { __sync_lock_release(&g_kern_lock); }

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
}

static void LOG(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    if (g_log) {
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fprintf(g_log, "\n");
        fflush(g_log);
    }
}

// kernel memory helpers
static int rd(uint64_t a, void *v, size_t n) {
    klock(); int r = kernel_proc_copyout(g_pid, (intptr_t)a, v, n); kunlock();
    return r;
}
static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }

// check if a 64-bit value looks like a valid pointer (in game address space)
static int is_ptr(uint64_t v) {
    return v >= 0x400000 && v < 0x80000000000ull && (v & 3) == 0;
}

// find GTA VI process
static int title_of_pid(pid_t pid, char out[16]) {
    uint8_t info[0x100]; memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return -1;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) {
            uint8_t c = info[i + k];
            if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break;
        }
        if (k == 9) { memcpy(out, info + i, 9); out[9] = 0; return 0; }
    }
    return -1;
}

static pid_t find_gta(void) {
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

// ---- ped structure types (discovered offsets) ----

typedef struct {
    uint64_t addr;      // address in game memory
    uint8_t  data[SNAP_SIZE];
} snapshot_t;

typedef struct {
    uint64_t addr;
    uint64_t value;
    int      offset;
} tracked_ptr_t;

// ---- walk ped and collect pointers ----

static int walk_object(uint64_t obj_addr, tracked_ptr_t *out, int max) {
    uint8_t buf[SNAP_SIZE];
    if (rd(obj_addr, buf, SNAP_SIZE)) return 0;
    int n = 0;
    for (int off = 0; off + 8 <= SNAP_SIZE && n < max; off += 8) {
        uint64_t v;
        memcpy(&v, buf + off, 8);
        if (is_ptr(v)) {
            out[n].addr = obj_addr + off;
            out[n].value = v;
            out[n].offset = off;
            n++;
        }
    }
    return n;
}

// ---- dump hex region ----

static void dump_hex(const char *label, uint64_t addr, const uint8_t *data, int len) {
    LOG("--- %s @ 0x%llx (%d bytes) ---", label, (unsigned long long)addr, len);
    for (int i = 0; i < len; i += 32) {
        char line[256], *p = line;
        p += sprintf(p, "  +%04x: ", i);
        for (int j = 0; j < 32 && i + j < len; j++)
            p += sprintf(p, "%02x ", data[i + j]);
        LOG("%s", line);
    }
}

// ---- ECS component dump ----

static void dump_ecs_components(uint64_t ped_addr) {
    uint32_t eid = 0;
    if (rd(ped_addr + 0x9C, &eid, 4)) { LOG("ecs: can't read entity id"); return; }
    if ((eid & 0x3E0000) != 0x60000) { LOG("ecs: entity id %#x doesn't look right", eid); return; }

    uint32_t slots = 0;
    uint64_t words = 0, tbl = 0;
    if (rd(g_base + RVA_ECS_STR, &slots, 4)) return;
    if (rd(g_base + RVA_ECS_WRD, &words, 8) || !words) return;
    if (rd(g_base + RVA_ECS_TBL, &tbl, 8) || !tbl) return;

    LOG("ecs: entity_id=%#x slots=%u words=%llx tbl=%llx",
        eid, slots, (unsigned long long)words, (unsigned long long)tbl);

    uint32_t base_idx = (eid & 0x1FFFF) * slots;

    // scan all component slots for this entity
    int found = 0;
    for (uint32_t s = 0; s < slots && s < 256; s++) {
        uint16_t w = 0xFFFF;
        if (rd(words + (uint64_t)(base_idx + s) * 2, &w, 2) || w == 0xFFFF) continue;

        uint64_t cbase = 0, cstride = 0;
        if (rd(tbl + s * 0x10, &cbase, 8) || !cbase) continue;
        if (rd(tbl + s * 0x10 + 8, &cstride, 8) || !cstride) continue;

        uint64_t comp_addr = cbase + (uint64_t)w * cstride;
        uint8_t peek[64];
        if (rd(comp_addr, peek, sizeof peek)) continue;

        LOG("  slot %3u: idx=%u base=%llx stride=%llu comp=%llx",
            s, w, (unsigned long long)cbase, (unsigned long long)cstride,
            (unsigned long long)comp_addr);

        // show first 64 bytes of each component
        char hex[200], *hp = hex;
        for (int j = 0; j < 64 && j < (int)cstride; j++)
            hp += sprintf(hp, "%02x ", peek[j]);
        LOG("    data: %s", hex);

        found++;
    }
    LOG("ecs: %d components found for entity %#x", found, eid);
}

// ---- main scan loop ----

typedef struct {
    uint64_t ped;           // ped pointer value
    uint8_t  ped_snap[SNAP_SIZE];
    tracked_ptr_t ptrs[MAX_PTRS];
    int      nptrs;
    // second-level snapshots (pointers from ped's pointers)
    uint8_t  sub_snaps[MAX_PTRS][256];
    uint64_t sub_addrs[MAX_PTRS];
    int      nsubs;
} scan_state_t;

static scan_state_t g_prev, g_cur;

static int take_snapshot(scan_state_t *s) {
    s->ped = rq(g_base + RVA_PED);
    if (!s->ped || !is_ptr(s->ped)) return -1;
    if (rd(s->ped, s->ped_snap, SNAP_SIZE)) return -1;

    s->nptrs = walk_object(s->ped, s->ptrs, MAX_PTRS);

    // second level: snapshot first 256 bytes of each pointer target
    s->nsubs = 0;
    for (int i = 0; i < s->nptrs && s->nsubs < MAX_PTRS; i++) {
        uint64_t target = s->ptrs[i].value;
        if (!rd(target, s->sub_snaps[s->nsubs], 256)) {
            s->sub_addrs[s->nsubs] = target;
            s->nsubs++;
        }
    }
    return 0;
}

static void compare_snapshots(const scan_state_t *prev, const scan_state_t *cur) {
    int changes = 0;

    // compare ped direct data
    for (int off = 0; off < SNAP_SIZE; off += 8) {
        uint64_t pv, cv;
        memcpy(&pv, prev->ped_snap + off, 8);
        memcpy(&cv, cur->ped_snap + off, 8);
        if (pv != cv) {
            LOG("  PED+%04x: %016llx -> %016llx%s",
                off, (unsigned long long)pv, (unsigned long long)cv,
                (is_ptr(pv) && is_ptr(cv)) ? " [PTR CHANGE]" : "");
            changes++;
        }
    }

    // compare sub-snapshots (things ped points to)
    for (int i = 0; i < prev->nsubs && i < cur->nsubs; i++) {
        if (prev->sub_addrs[i] != cur->sub_addrs[i]) {
            LOG("  SUB[%d] addr changed: %llx -> %llx",
                i, (unsigned long long)prev->sub_addrs[i],
                (unsigned long long)cur->sub_addrs[i]);
            changes++;
            continue;
        }
        for (int off = 0; off < 256; off += 8) {
            uint64_t pv, cv;
            memcpy(&pv, prev->sub_snaps[i] + off, 8);
            memcpy(&cv, cur->sub_snaps[i] + off, 8);
            if (pv != cv) {
                LOG("  SUB[%d] *(%llx)+%04x: %016llx -> %016llx%s",
                    i, (unsigned long long)cur->sub_addrs[i], off,
                    (unsigned long long)pv, (unsigned long long)cv,
                    (is_ptr(pv) && is_ptr(cv)) ? " [PTR]" : "");
                changes++;
            }
        }
    }

    if (!changes)
        LOG("  (no changes)");
}

static void initial_dump(uint64_t ped) {
    uint8_t buf[SNAP_SIZE];
    if (rd(ped, buf, SNAP_SIZE)) { LOG("can't read ped"); return; }

    LOG("=== PED STRUCTURE @ 0x%llx ===", (unsigned long long)ped);
    dump_hex("ped raw", ped, buf, 0x200);

    // vtable
    uint64_t vt;
    memcpy(&vt, buf, 8);
    if (is_ptr(vt)) {
        LOG("\nvtable @ 0x%llx (RVA %#llx)", (unsigned long long)vt,
            (unsigned long long)(vt - g_base));
        uint8_t vtbuf[128];
        if (!rd(vt, vtbuf, 128))
            dump_hex("vtable slots", vt, vtbuf, 128);
    }

    // pointers in ped — these may be drawable, skeleton, component list, etc
    LOG("\n=== POINTERS IN PED (first 0x%x bytes) ===", SNAP_SIZE);
    int nptrs = 0;
    for (int off = 0; off < SNAP_SIZE; off += 8) {
        uint64_t v;
        memcpy(&v, buf + off, 8);
        if (is_ptr(v)) {
            uint64_t sub_vt = rq(v); // read vtable of target
            LOG("  +%04x -> %016llx (target vt RVA: %#llx)",
                off, (unsigned long long)v,
                is_ptr(sub_vt) ? (unsigned long long)(sub_vt - g_base) : 0ull);
            nptrs++;
        }
    }
    LOG("total pointers: %d", nptrs);

    // ECS components
    LOG("\n=== ECS COMPONENTS ===");
    dump_ecs_components(ped);
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_scan starting — log at %s", LOG_FILE);
    notify("Hair Scan: starting...");

    unlink(KILL_FILE);  // clear stale kill file
    notify("Hair Scan: waiting for GTA VI...");
    for (;;) {
        if (should_stop()) { LOG("kill file found, exiting"); notify("Hair Scan: stopped."); goto done; }
        g_pid = find_gta();
        if (g_pid >= 0) break;
        LOG("GTA VI not running, retrying in 5s...");
        sleep(5);
    }
    LOG("GTA VI pid %d", (int)g_pid);
    notify("Hair Scan: GTA VI pid %d", (int)g_pid);

    // Wait for ped pointer to be valid (player must be spawned in world)
    uint64_t ped = 0;
    for (int wait = 0; wait < 120; wait++) {
        if (should_stop()) { LOG("kill file found, exiting"); notify("Hair Scan: stopped."); goto done; }
        ped = rq(g_base + RVA_PED);
        LOG("ped probe %d: raw=0x%llx (is_ptr=%d)", wait, (unsigned long long)ped, is_ptr(ped));
        if (ped && is_ptr(ped)) break;
        if (wait == 0) notify("Hair Scan: waiting for player spawn...");
        if ((wait % 20) == 0 && wait > 0)
            notify("Hair Scan: still waiting (%ds)... raw=%llx", wait * 2, (unsigned long long)ped);
        ped = 0;
        sleep(2);
    }
    if (!ped || !is_ptr(ped)) { LOG("ped pointer invalid after 240s: %llx", (unsigned long long)ped); notify("Hair Scan: ped invalid after wait!"); return 1; }
    LOG("player ped @ 0x%llx", (unsigned long long)ped);
    notify("Hair Scan: ped @ 0x%llx", (unsigned long long)ped);

    // phase 1: dump everything we can see from the ped
    initial_dump(ped);
    notify("Hair Scan: dump done, monitoring...");

    // phase 2: continuous monitoring for changes
    LOG("\n========================================");
    LOG("MONITORING — go to a barber and change hair style");
    LOG("Press Ctrl+C or kill to stop");
    LOG("========================================\n");

    if (take_snapshot(&g_prev)) { LOG("initial snapshot failed"); notify("Hair Scan: snapshot failed!"); return 1; }

    int tick = 0;
    for (;;) {
        usleep(SCAN_INTERVAL_US);
        if (should_stop()) { LOG("kill file found at tick %d, exiting", tick); notify("Hair Scan: stopped."); break; }
        if (take_snapshot(&g_cur)) { LOG("tick %d: snapshot failed, retrying...", tick); continue; }

        // only log if something changed
        int any_diff = 0;
        if (memcmp(g_prev.ped_snap, g_cur.ped_snap, SNAP_SIZE)) any_diff = 1;
        if (!any_diff) {
            for (int i = 0; i < g_prev.nsubs && i < g_cur.nsubs; i++) {
                if (g_prev.sub_addrs[i] != g_cur.sub_addrs[i] ||
                    memcmp(g_prev.sub_snaps[i], g_cur.sub_snaps[i], 256)) {
                    any_diff = 1;
                    break;
                }
            }
        }

        if (any_diff) {
            LOG("\n>>> CHANGE DETECTED at tick %d <<<", tick);
            notify("Hair Scan: CHANGE at tick %d!", tick);
            compare_snapshots(&g_prev, &g_cur);
            memcpy(&g_prev, &g_cur, sizeof(scan_state_t));
        }

        tick++;
        if ((tick % 60) == 0) {
            LOG("... tick %d, still watching (ped=%llx)", tick, (unsigned long long)g_cur.ped);
            notify("Hair Scan: tick %d, watching...", tick);
        }
    }

done:
    unlink(KILL_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
