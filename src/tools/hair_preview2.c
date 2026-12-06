// hair_preview2.c — Monitor the barber preview ped's hair slot.
// Found at player_ped + 0x10000 + slot1*0x100.
// Watches for hash changes as user cycles through styles at the barber.
// Creates /data/hair_preview2.stop to terminate.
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
#define LOG_FILE     "/data/hair_preview2.log"
#define STOP_FILE    "/data/hair_preview2.stop"
#define ACTIVE_VT    0xa55c0b0ull
#define PREVIEW_OFF  0x10000ull  // preview ped offset from player ped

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

#define MAX_HASHES 512
static uint32_t seen_hashes[MAX_HASHES];
static int n_seen = 0;

static int hash_is_new(uint32_t h) {
    for (int i = 0; i < n_seen; i++)
        if (seen_hashes[i] == h) return 0;
    return 1;
}
static void hash_add(uint32_t h) {
    if (n_seen < MAX_HASHES && hash_is_new(h))
        seen_hashes[n_seen++] = h;
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(STOP_FILE);
    LOG("hair_preview2: monitoring barber preview ped");
    LOG("Cycle through hairstyles at the barber.");
    LOG("Create %s to stop.\n", STOP_FILE);
    notify("Preview Monitor: waiting for barber...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = 0;
    for (int retry = 0; retry < 30; retry++) {
        ped = rq(g_base + RVA_PED);
        if (ped && is_ptr(ped)) break;
        LOG("ped=0x%llx (attempt %d/30, waiting...)", (unsigned long long)ped, retry+1);
        sleep(2);
    }
    if (!ped || !is_ptr(ped)) { LOG("ped invalid after retries"); goto done; }
    LOG("player ped @ 0x%llx", (unsigned long long)ped);

    // Preview ped hair slot = player_ped + PREVIEW_OFF + slot1*0x100
    uint64_t preview_hair = ped + PREVIEW_OFF + 0x100;
    // Also check a few other candidate offsets in case 0x10000 isn't stable
    uint64_t candidates[] = {
        ped + 0x10000 + 0x100,  // found in scan
        ped + 0x20000 + 0x100,  // next ped slot
        ped + 0x08000 + 0x100,  // half-ped
    };
    int n_cand = 3;

    LOG("preview hair candidates:");
    for (int i = 0; i < n_cand; i++)
        LOG("  [%d] 0x%llx", i, (unsigned long long)candidates[i]);

    uint32_t prev_hash = 0;
    int prev_active = 0;
    int change_count = 0;
    int iteration = 0;
    int active_candidate = -1; // which candidate is currently active

    while (access(STOP_FILE, F_OK) != 0) {
        iteration++;

        // Check all candidates for activity
        for (int c = 0; c < n_cand; c++) {
            uint64_t blk = candidates[c];
            uint64_t vt = rq(blk);
            int active = (vt == ACTIVE_VT);

            if (active && active_candidate != c) {
                // Verify it's really hair (comp_id=0x02)
                uint8_t cid;
                rd(blk + 0x9C, &cid, 1);
                if (cid == 0x02) {
                    active_candidate = c;
                    LOG("\n*** Preview ped detected at candidate[%d] = 0x%llx ***",
                        c, (unsigned long long)blk);
                    notify("Barber active!");
                }
            }
        }

        if (active_candidate < 0) {
            // No preview ped active yet — keep waiting
            if (iteration % 100 == 0) {
                LOG("... waiting for barber (iteration %d)", iteration);
            }
            usleep(100000);
            continue;
        }

        // Monitor the active preview ped's hair slot
        uint64_t blk = candidates[active_candidate];
        uint64_t vt = rq(blk);
        int active = (vt == ACTIVE_VT);

        if (!active) {
            if (prev_active) {
                LOG("\n--- Preview ped deactivated (left barber?) ---");
                LOG("  Collected %d unique hashes so far\n", n_seen);
                notify("Barber closed: %d styles", n_seen);
                prev_active = 0;
                active_candidate = -1;
            }
            usleep(100000);
            continue;
        }

        uint32_t hash;
        rd(blk + 0xF8, &hash, 4);

        if (hash != prev_hash || !prev_active) {
            change_count++;

            uint64_t drw = rq(blk + 0x20);
            uint64_t data = rq(blk + 0xD8);

            LOG("--- Style #%d: hash=0x%04x drw=0x%llx data=%s ---",
                change_count, hash, (unsigned long long)drw,
                data == 0 ? "NULL" : "set");

            if (hash != 0) {
                hash_add(hash);

                // Get vertex count and material info
                if (is_ptr(drw)) {
                    uint8_t lod0_cnt;
                    rd(drw + 0xC8, &lod0_cnt, 1);
                    uint64_t lod0_ptr = rq(drw + 0xC0);
                    int total_verts = 0;
                    if (is_ptr(lod0_ptr) && lod0_cnt > 0 && lod0_cnt <= 32) {
                        uint8_t geo[0x40];
                        for (int e = 0; e < lod0_cnt && e < 8; e++) {
                            rd(lod0_ptr + e * 0x40, geo, 0x40);
                            uint16_t cv;
                            memcpy(&cv, geo + 0x0E, 2);
                            total_verts += cv;
                        }
                    }

                    // Material hash
                    uint64_t mat_arr = rq(drw + 0x1C0);
                    uint32_t mat_hash = 0;
                    int mat_count = 0;
                    if (is_ptr(mat_arr)) {
                        for (int m = 0; m < 16; m++) {
                            uint64_t mp = rq(mat_arr + m * 0x20);
                            if (!is_ptr(mp)) break;
                            mat_count++;
                            if (m == 0) rd(mp + 8, &mat_hash, 4);
                        }
                    }

                    LOG("  verts=%d lod0=%d mats=%d shader=0x%08x",
                        total_verts, lod0_cnt, mat_count, mat_hash);

                    // Also check entity type
                    uint64_t entity = rq(blk + 0x10);
                    uint64_t evt = is_ptr(entity) ? rq(entity) : 0;
                    LOG("  entity=0x%llx (vt RVA 0x%llx)",
                        (unsigned long long)entity,
                        is_ptr(evt) ? (unsigned long long)(evt - g_base) : 0ull);

                    notify("#%d: 0x%04x %dv %dm",
                        change_count, hash, total_verts, mat_count);
                }
            }

            prev_hash = hash;
            prev_active = 1;
        }

        // Also monitor the player ped's hair slot for comparison
        if (iteration % 50 == 0) {
            uint64_t ph = ped + 0x100;
            uint64_t pvt = rq(ph);
            uint32_t phash;
            rd(ph + 0xF8, &phash, 4);
            int pact = (pvt == ACTIVE_VT);
            if (iteration % 500 == 0) {
                LOG("  [player hair: %s hash=0x%04x] (iter %d, %d styles)",
                    pact ? "active" : "inactive", phash, iteration, n_seen);
            }
        }

        usleep(50000); // 50ms for faster capture of rapid cycling
    }

    LOG("\n\n========================================");
    LOG("HAIR STYLE CATALOG — %d unique hashes", n_seen);
    LOG("========================================");
    for (int i = 0; i < n_seen; i++)
        LOG("  style[%2d] = 0x%04x", i, seen_hashes[i]);
    LOG("Total changes detected: %d", change_count);
    notify("Done! %d styles cataloged", n_seen);

done:
    unlink(STOP_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
