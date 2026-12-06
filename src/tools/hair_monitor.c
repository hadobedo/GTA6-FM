// hair_monitor.c — Live monitor for hair slot changes at the barber.
// Watches slot 1 (hair component) and logs every hash change.
// Run this while cycling through hairstyles at the barber.
// Creates /data/hair_monitor.stop to terminate.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#define TITLE        "PPSA38500"
#define BASE         0x400000ull
#define RVA_PED      0xDCDBCB0u
#define LOG_FILE     "/data/hair_monitor.log"
#define STOP_FILE    "/data/hair_monitor.stop"
#define ACTIVE_VT_RVA 0xa15c0b0u
#define HAIR_SLOT    1

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;
static volatile int g_kern_lock;
static inline void klock(void) { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
static inline void kunlock(void) { __sync_lock_release(&g_kern_lock); }

static void notify(const char *fmt, ...) {
    char msg[256]; va_list a;
    va_start(a, fmt); vsnprintf(msg, sizeof msg, fmt, a); va_end(a);
    struct __attribute__((packed)) { int32_t f[11]; uint8_t use_icon; char message[1024]; char icon[1024]; char pad[1027]; } req;
    _Static_assert(sizeof(req) == 0xc30, "");
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}
static void LOG(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n");
    if (g_log) { va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap); fprintf(g_log, "\n"); fflush(g_log); }
}
static int rd(uint64_t a, void *v, size_t n) {
    klock(); int r = kernel_proc_copyout(g_pid, (intptr_t)a, v, n); kunlock(); return r;
}
static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
static int is_ptr(uint64_t v) { return v >= 0x400000 && v < 0x80000000000ull && (v & 3) == 0; }

static int title_of_pid(pid_t pid, char out[16]) {
    uint8_t info[0x100]; memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return -1;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) { uint8_t c = info[i+k]; if (k < 4 ? (c<'A'||c>'Z') : (c<'0'||c>'9')) break; }
        if (k == 9) { memcpy(out, info+i, 9); out[9] = 0; return 0; }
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
        if (ki->ki_structsize <= 0) break; p += ki->ki_structsize;
        if (ki->ki_pid <= 0 || strncmp(ki->ki_comm, "eboot.bin", 9)) continue;
        if (!title_of_pid(ki->ki_pid, tid) && !strcmp(tid, TITLE)) { found = ki->ki_pid; break; }
    }
    free(buf); return found;
}

// Track all seen hashes
#define MAX_HASHES 256
static uint32_t seen_hashes[MAX_HASHES];
static int n_seen = 0;

static int is_new_hash(uint32_t h) {
    for (int i = 0; i < n_seen; i++)
        if (seen_hashes[i] == h) return 0;
    return 1;
}

static void add_hash(uint32_t h) {
    if (n_seen < MAX_HASHES && is_new_hash(h))
        seen_hashes[n_seen++] = h;
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(STOP_FILE);
    LOG("hair_monitor starting — cycle through hairstyles at barber");
    LOG("Create /data/hair_monitor.stop to terminate\n");
    notify("Hair Monitor: watching slot 1...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    uint64_t hair_blk = ped + (uint64_t)HAIR_SLOT * 0x100;

    // Also monitor a secondary slot that might hold hair physics
    // We'll watch ALL slots for data=0 blocks appearing/disappearing

    uint32_t prev_hash = 0;
    int prev_active = 0;
    uint64_t prev_drw = 0;
    uint32_t prev_mat_hash = 0;
    int change_count = 0;
    int iteration = 0;

    // Snapshot all 64 slots' hashes at start
    uint32_t slot_hashes[64];
    int slot_active[64];
    for (int b = 0; b < 64; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        slot_active[b] = is_ptr(vt) && (vt - g_base) == ACTIVE_VT_RVA;
        rd(blk + 0xF8, &slot_hashes[b], 4);
    }

    while (access(STOP_FILE, F_OK) != 0) {
        iteration++;

        // Read hair slot
        uint64_t vt = rq(hair_blk);
        int active = is_ptr(vt) && (vt - g_base) == ACTIVE_VT_RVA;
        uint32_t hash;
        rd(hair_blk + 0xF8, &hash, 4);
        uint64_t drw = rq(hair_blk + 0x20);
        uint64_t data = rq(hair_blk + 0xD8);

        // Detect changes
        int changed = 0;
        if (hash != prev_hash || active != prev_active) {
            changed = 1;
            change_count++;

            const char *state = active ? "ACTIVE" : "inactive";
            LOG("\n--- Change #%d (iteration %d) ---", change_count, iteration);
            LOG("  Slot 1: %s hash=0x%04x drw=0x%llx data=%s",
                state, hash, (unsigned long long)drw,
                data == 0 ? "NULL" : "set");

            if (active && hash != 0) {
                add_hash(hash);

                int total_verts = 0;
                uint8_t lod0_cnt = 0;

                // Read first material hash for the new drawable
                if (is_ptr(drw)) {
                    uint64_t mat_arr = rq(drw + 0x1C0);
                    if (is_ptr(mat_arr)) {
                        uint64_t mp = rq(mat_arr);
                        if (is_ptr(mp)) {
                            uint32_t mh;
                            rd(mp + 8, &mh, 4);
                            LOG("  First material hash: 0x%08x%s",
                                mh, mh != prev_mat_hash ? " (CHANGED)" : "");
                            prev_mat_hash = mh;
                        }
                    }

                    rd(drw + 0xC8, &lod0_cnt, 1);
                    uint64_t lod0_ptr = rq(drw + 0xC0);
                    if (is_ptr(lod0_ptr) && lod0_cnt > 0 && lod0_cnt <= 32) {
                        uint8_t geo[0x40];
                        for (int e = 0; e < lod0_cnt && e < 8; e++) {
                            rd(lod0_ptr + e * 0x40, geo, 0x40);
                            uint16_t cv;
                            memcpy(&cv, geo + 0x0E, 2);
                            total_verts += cv;
                        }
                    }
                    LOG("  LOD0: %d entries, %d total vertices", lod0_cnt, total_verts);
                }

                // Check all data=0 blocks (might be secondary hair blocks)
                int data0_count = 0;
                for (int s = 0; s < 64; s++) {
                    uint64_t sblk = ped + (uint64_t)s * 0x100;
                    uint64_t bvt = rq(sblk);
                    if (!is_ptr(bvt) || (bvt - g_base) != ACTIVE_VT_RVA) continue;
                    uint64_t bd = rq(sblk + 0xD8);
                    if (bd == 0) {
                        uint32_t bh;
                        rd(sblk + 0xF8, &bh, 4);
                        LOG("  data=0 block at slot %d: hash=0x%04x", s, bh);
                        data0_count++;
                    }
                }
                if (data0_count == 0) LOG("  No data=0 blocks");

                char nmsg[128];
                snprintf(nmsg, sizeof nmsg, "Hair #%d: 0x%04x (%d verts)",
                    change_count, hash, total_verts);
                notify(nmsg);
            } else if (!active) {
                LOG("  (hair unequipped)");
                notify("Hair: unequipped");
            }

            prev_hash = hash;
            prev_active = active;
            prev_drw = drw;
        }

        // Also check for hash changes in OTHER slots (detect reorganization)
        for (int b = 0; b < 64; b++) {
            uint64_t blk = ped + (uint64_t)b * 0x100;
            uint64_t bvt = rq(blk);
            int ba = is_ptr(bvt) && (bvt - g_base) == ACTIVE_VT_RVA;
            uint32_t bh;
            rd(blk + 0xF8, &bh, 4);
            if (ba != slot_active[b] || bh != slot_hashes[b]) {
                if (b != HAIR_SLOT) { // Don't double-report slot 1
                    LOG("  [slot %d changed: %s→%s hash 0x%04x→0x%04x]",
                        b, slot_active[b] ? "active" : "inactive",
                        ba ? "active" : "inactive",
                        slot_hashes[b], bh);
                }
                slot_active[b] = ba;
                slot_hashes[b] = bh;
            }
        }

        usleep(100000); // 100ms polling interval

        // Print progress every ~10 seconds
        if (iteration % 100 == 0) {
            LOG("... monitoring (iteration %d, %d changes, %d unique hashes)",
                iteration, change_count, n_seen);
        }
    }

    LOG("\n\n========== HAIR MONITOR SUMMARY ==========");
    LOG("Total changes detected: %d", change_count);
    LOG("Unique hair hashes collected: %d", n_seen);
    for (int i = 0; i < n_seen; i++)
        LOG("  style[%d] = 0x%04x", i, seen_hashes[i]);
    notify("Hair Monitor: %d styles found", n_seen);

done:
    unlink(STOP_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
