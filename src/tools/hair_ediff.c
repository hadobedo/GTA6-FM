// hair_ediff.c — Diff watcher for the barber preview entity.
// Reads the entity + drawable internal memory every 20ms.
// Reports WHICH BYTES change when cycling styles.
// This reveals the field that controls style variation.
// Create /data/ediff.stop to terminate.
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
#define LOG_FILE     "/data/ediff.log"
#define STOP_FILE    "/data/ediff.stop"
#define ACTIVE_VT    0xa55c0b0ull
#define PREVIEW_OFF  0x10000ull
#define ENT_SIZE     0x400   // 1024 bytes of entity
#define DRW_SIZE     0x200   // 512 bytes of drawable header
#define MAT_SIZE     0x200   // 512 bytes of first material
#define BLK_SIZE     0x100   // component block

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;
static volatile int g_kern_lock;
static inline void klock(void) { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
static inline void kunlock(void) { __sync_lock_release(&g_kern_lock); }

static void notify(const char *msg) {
    struct __attribute__((packed)) { int32_t f[11]; uint8_t use_icon; char message[1024]; char icon[1024]; char pad[1027]; } req;
    _Static_assert(sizeof(req) == 0xc30, "");
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

static char logbuf[2048];
static void LOG(const char *s) {
    printf("%s\n", s);
    if (g_log) { fprintf(g_log, "%s\n", s); fflush(g_log); }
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

// Track change frequency per offset
#define TOTAL_WATCH (BLK_SIZE + ENT_SIZE + DRW_SIZE + MAT_SIZE)
static int change_count[TOTAL_WATCH];

static void report_diff(const uint8_t *prev, const uint8_t *curr, int size,
                        const char *label, int base_offset, int change_num) {
    int diffs = 0;
    for (int i = 0; i < size; i++) {
        if (prev[i] != curr[i]) diffs++;
    }
    if (diffs == 0) return;

    snprintf(logbuf, sizeof logbuf, "  %s: %d bytes changed", label, diffs);
    LOG(logbuf);

    // Report each changed offset (up to 32 for readability)
    int reported = 0;
    for (int i = 0; i < size && reported < 32; i++) {
        if (prev[i] == curr[i]) continue;

        // Also show as 32-bit and 64-bit values for context
        uint32_t pv32 = 0, cv32 = 0;
        uint64_t pv64 = 0, cv64 = 0;
        if (i + 4 <= size) { memcpy(&pv32, prev + i, 4); memcpy(&cv32, curr + i, 4); }
        if (i + 8 <= size) { memcpy(&pv64, prev + i, 8); memcpy(&cv64, curr + i, 8); }

        // Check if this is part of a pointer change
        int is_ptr_off = (i % 8 == 0) && i + 8 <= size && is_ptr(cv64);

        snprintf(logbuf, sizeof logbuf,
            "    +0x%03x: 0x%02x→0x%02x (u32: 0x%08x→0x%08x%s)",
            i, prev[i], curr[i], pv32, cv32,
            is_ptr_off ? " PTR" : "");
        LOG(logbuf);

        change_count[base_offset + i]++;
        reported++;

        // Skip remaining bytes of the same 4-byte or 8-byte word
        if (i + 4 <= size) {
            int skip = 0;
            for (int j = i+1; j < i+4 && j < size; j++)
                if (prev[j] != curr[j]) skip++;
            if (skip > 0) {
                i += 3; // skip to end of this 32-bit word (loop will i++)
                reported += skip;
            }
        }
    }
    if (diffs > reported) {
        snprintf(logbuf, sizeof logbuf, "    ... and %d more changes", diffs - reported);
        LOG(logbuf);
    }
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(STOP_FILE);
    LOG("ediff: entity diff watcher for barber preview");
    LOG("Cycle through hairstyles. Create /data/ediff.stop to end.");
    notify("EDiff: waiting for barber...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = 0;
    for (int r = 0; r < 30; r++) {
        ped = rq(g_base + RVA_PED);
        if (ped && is_ptr(ped)) break;
        sleep(2);
    }
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }

    uint64_t pblk_addr = ped + PREVIEW_OFF + 0x100;
    snprintf(logbuf, sizeof logbuf, "ped=0x%llx preview_hair=0x%llx",
        (unsigned long long)ped, (unsigned long long)pblk_addr);
    LOG(logbuf);

    // Buffers for current and previous state
    uint8_t blk_prev[BLK_SIZE], blk_curr[BLK_SIZE];
    uint8_t ent_prev[ENT_SIZE], ent_curr[ENT_SIZE];
    uint8_t drw_prev[DRW_SIZE], drw_curr[DRW_SIZE];
    uint8_t mat_prev[MAT_SIZE], mat_curr[MAT_SIZE];
    int has_prev = 0;

    int iteration = 0;
    int changes = 0;
    int barber_active = 0;

    memset(change_count, 0, sizeof change_count);

    while (access(STOP_FILE, F_OK) != 0) {
        iteration++;

        // Read the component block
        if (rd(pblk_addr, blk_curr, BLK_SIZE)) {
            usleep(20000);
            continue;
        }

        uint64_t vt;
        memcpy(&vt, blk_curr, 8);
        if (vt != ACTIVE_VT || blk_curr[0x9C] != 0x02) {
            if (barber_active && has_prev) {
                LOG("-- barber inactive --");
                barber_active = 0;
            }
            has_prev = 0;
            usleep(50000);
            continue;
        }

        if (!barber_active) {
            barber_active = 1;
            LOG("*** BARBER ACTIVE ***");
            notify("Barber active! Cycle styles now.");
        }

        // Read entity
        uint64_t ent_addr;
        memcpy(&ent_addr, blk_curr + 0x10, 8);
        int have_ent = is_ptr(ent_addr) && !rd(ent_addr, ent_curr, ENT_SIZE);

        // Read drawable header
        uint64_t drw_addr;
        memcpy(&drw_addr, blk_curr + 0x20, 8);
        int have_drw = is_ptr(drw_addr) && !rd(drw_addr, drw_curr, DRW_SIZE);

        // Read first material
        int have_mat = 0;
        uint64_t mat_addr = 0;
        if (have_drw) {
            uint64_t mat_arr;
            memcpy(&mat_arr, drw_curr + 0x1C0, 8);
            if (is_ptr(mat_arr)) {
                uint64_t mp = rq(mat_arr);
                if (is_ptr(mp)) {
                    mat_addr = mp;
                    have_mat = !rd(mp, mat_curr, MAT_SIZE);
                }
            }
        }

        if (!has_prev) {
            // First capture — save as baseline, dump initial state
            memcpy(blk_prev, blk_curr, BLK_SIZE);
            if (have_ent) memcpy(ent_prev, ent_curr, ENT_SIZE);
            if (have_drw) memcpy(drw_prev, drw_curr, DRW_SIZE);
            if (have_mat) memcpy(mat_prev, mat_curr, MAT_SIZE);
            has_prev = 1;

            snprintf(logbuf, sizeof logbuf,
                "Baseline: ent=0x%llx drw=0x%llx mat=0x%llx",
                (unsigned long long)ent_addr,
                (unsigned long long)drw_addr,
                (unsigned long long)mat_addr);
            LOG(logbuf);

            // Dump key entity fields
            LOG("Entity first 128 bytes:");
            for (int r = 0; r < 128 && have_ent; r += 16) {
                snprintf(logbuf, sizeof logbuf,
                    "  ent+%02x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                    r,
                    ent_curr[r+0], ent_curr[r+1], ent_curr[r+2], ent_curr[r+3],
                    ent_curr[r+4], ent_curr[r+5], ent_curr[r+6], ent_curr[r+7],
                    ent_curr[r+8], ent_curr[r+9], ent_curr[r+10], ent_curr[r+11],
                    ent_curr[r+12], ent_curr[r+13], ent_curr[r+14], ent_curr[r+15]);
                LOG(logbuf);
            }
            continue;
        }

        // Compare with previous state
        int blk_diff = memcmp(blk_prev, blk_curr, BLK_SIZE) != 0;
        int ent_diff = have_ent && memcmp(ent_prev, ent_curr, ENT_SIZE) != 0;
        int drw_diff = have_drw && memcmp(drw_prev, drw_curr, DRW_SIZE) != 0;
        int mat_diff = have_mat && memcmp(mat_prev, mat_curr, MAT_SIZE) != 0;

        if (blk_diff || ent_diff || drw_diff || mat_diff) {
            changes++;
            snprintf(logbuf, sizeof logbuf,
                "\n=== CHANGE #%d (iter %d) blk=%d ent=%d drw=%d mat=%d ===",
                changes, iteration, blk_diff, ent_diff, drw_diff, mat_diff);
            LOG(logbuf);

            if (blk_diff) report_diff(blk_prev, blk_curr, BLK_SIZE, "BLOCK", 0, changes);
            if (ent_diff) report_diff(ent_prev, ent_curr, ENT_SIZE, "ENTITY", BLK_SIZE, changes);
            if (drw_diff) report_diff(drw_prev, drw_curr, DRW_SIZE, "DRAWABLE", BLK_SIZE+ENT_SIZE, changes);
            if (mat_diff) report_diff(mat_prev, mat_curr, MAT_SIZE, "MATERIAL", BLK_SIZE+ENT_SIZE+DRW_SIZE, changes);

            memcpy(blk_prev, blk_curr, BLK_SIZE);
            if (have_ent) memcpy(ent_prev, ent_curr, ENT_SIZE);
            if (have_drw) memcpy(drw_prev, drw_curr, DRW_SIZE);
            if (have_mat) memcpy(mat_prev, mat_curr, MAT_SIZE);

            char nm[64];
            snprintf(nm, sizeof nm, "Change #%d", changes);
            notify(nm);
        }

        if (iteration % 500 == 0) {
            snprintf(logbuf, sizeof logbuf, "... iter %d, %d changes", iteration, changes);
            LOG(logbuf);
        }

        usleep(20000); // 20ms
    }

    // Summary: which offsets changed most
    LOG("\n========================================");
    LOG("CHANGE FREQUENCY MAP (offsets that changed):");
    LOG("========================================");

    LOG("BLOCK offsets:");
    for (int i = 0; i < BLK_SIZE; i++)
        if (change_count[i] > 0) {
            snprintf(logbuf, sizeof logbuf, "  blk+0x%02x: %d times", i, change_count[i]);
            LOG(logbuf);
        }

    LOG("ENTITY offsets:");
    for (int i = 0; i < ENT_SIZE; i++)
        if (change_count[BLK_SIZE + i] > 0) {
            snprintf(logbuf, sizeof logbuf, "  ent+0x%03x: %d times", i, change_count[BLK_SIZE + i]);
            LOG(logbuf);
        }

    LOG("DRAWABLE offsets:");
    for (int i = 0; i < DRW_SIZE; i++)
        if (change_count[BLK_SIZE + ENT_SIZE + i] > 0) {
            snprintf(logbuf, sizeof logbuf, "  drw+0x%03x: %d times", i, change_count[BLK_SIZE + ENT_SIZE + i]);
            LOG(logbuf);
        }

    LOG("MATERIAL offsets:");
    for (int i = 0; i < MAT_SIZE; i++)
        if (change_count[BLK_SIZE + ENT_SIZE + DRW_SIZE + i] > 0) {
            snprintf(logbuf, sizeof logbuf, "  mat+0x%03x: %d times", i, change_count[BLK_SIZE + ENT_SIZE + DRW_SIZE + i]);
            LOG(logbuf);
        }

    snprintf(logbuf, sizeof logbuf, "\nTotal changes: %d", changes);
    LOG(logbuf);
    notify("EDiff done!");

done:
    unlink(STOP_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
