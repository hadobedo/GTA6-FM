// hair_diff.c — Snapshot all ped block data, wait for trigger, diff.
// Takes a snapshot of all blocks, waits for /data/hair_trigger file,
// takes another snapshot, and reports what changed.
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
#define LOG_FILE     "/data/hair_diff.log"
#define KILL_FILE    "/data/hair_diff.stop"
#define TRIGGER_FILE "/data/hair_trigger"
#define NUM_BLOCKS   12
#define DATA_OBJ_SZ  0x100
#define BLK_SZ       0x100

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;
static volatile int g_kern_lock;
static inline void klock(void)   { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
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
static int should_stop(void) { return access(KILL_FILE, F_OK) == 0; }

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

typedef struct {
    uint64_t ped;
    uint8_t  blk_data[NUM_BLOCKS][BLK_SZ];        // raw block bytes
    uint64_t data_obj_addr[NUM_BLOCKS];             // data obj pointer from blk+0xD8
    uint8_t  data_obj[NUM_BLOCKS][DATA_OBJ_SZ];    // data obj contents
    int      data_obj_valid[NUM_BLOCKS];
} snapshot_t;

static void take_snap(snapshot_t *s) {
    s->ped = rq(g_base + RVA_PED);
    for (int b = 0; b < NUM_BLOCKS; b++) {
        uint64_t addr = s->ped + (uint64_t)b * BLK_SZ;
        rd(addr, s->blk_data[b], BLK_SZ);

        uint64_t dobj;
        memcpy(&dobj, s->blk_data[b] + 0xD8, 8);
        s->data_obj_addr[b] = dobj;
        s->data_obj_valid[b] = 0;
        if (is_ptr(dobj) && !rd(dobj, s->data_obj[b], DATA_OBJ_SZ))
            s->data_obj_valid[b] = 1;
    }
}

static void diff_snaps(const snapshot_t *a, const snapshot_t *b) {
    int total = 0;
    for (int blk = 0; blk < NUM_BLOCKS; blk++) {
        int blk_changes = 0;

        // diff block raw data
        for (int off = 0; off < BLK_SZ; off += 8) {
            uint64_t va, vb;
            memcpy(&va, a->blk_data[blk] + off, 8);
            memcpy(&vb, b->blk_data[blk] + off, 8);
            if (va != vb) {
                if (!blk_changes) LOG("\n--- Block %d (PED+%04x) ---", blk, blk * BLK_SZ);
                LOG("  BLK+%04x: %016llx -> %016llx%s",
                    off, (unsigned long long)va, (unsigned long long)vb,
                    (is_ptr(va) && is_ptr(vb)) ? " [PTR]" :
                    (!va && is_ptr(vb)) ? " [NULL->PTR]" :
                    (is_ptr(va) && !vb) ? " [PTR->NULL]" : "");
                blk_changes++;
            }
        }

        // diff data objects
        if (a->data_obj_valid[blk] && b->data_obj_valid[blk]) {
            if (a->data_obj_addr[blk] != b->data_obj_addr[blk]) {
                if (!blk_changes) LOG("\n--- Block %d (PED+%04x) ---", blk, blk * BLK_SZ);
                LOG("  DATA OBJ ADDR: 0x%llx -> 0x%llx",
                    (unsigned long long)a->data_obj_addr[blk],
                    (unsigned long long)b->data_obj_addr[blk]);
                blk_changes++;
            }
            for (int off = 0; off < DATA_OBJ_SZ; off += 8) {
                uint64_t va, vb;
                memcpy(&va, a->data_obj[blk] + off, 8);
                memcpy(&vb, b->data_obj[blk] + off, 8);
                if (va != vb) {
                    if (!blk_changes) LOG("\n--- Block %d (PED+%04x) ---", blk, blk * BLK_SZ);
                    LOG("  DATA+%04x: %016llx -> %016llx%s",
                        off, (unsigned long long)va, (unsigned long long)vb,
                        (is_ptr(va) && is_ptr(vb)) ? " [PTR]" :
                        (!va && is_ptr(vb)) ? " [NULL->PTR]" :
                        (is_ptr(va) && !vb) ? " [PTR->NULL]" : "");
                    blk_changes++;
                }
            }
        }

        // Also diff the drawable pointer at blk+0x20
        uint64_t da = rq(a->ped + (uint64_t)blk * BLK_SZ + 0x20);
        uint64_t db_val = rq(b->ped + (uint64_t)blk * BLK_SZ + 0x20);
        // (can't diff live — both would read current)
        // We already have it in blk_data

        total += blk_changes;
    }
    LOG("\nTotal changes: %d", total);
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(KILL_FILE);
    unlink(TRIGGER_FILE);
    LOG("hair_diff starting");
    notify("Hair Diff: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); notify("Hair Diff: no game!"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); notify("Hair Diff: no ped!"); goto done; }
    LOG("ped @ 0x%llx, pid %d", (unsigned long long)ped, (int)g_pid);

    // Take BEFORE snapshot
    static snapshot_t snap_before, snap_after;
    take_snap(&snap_before);
    LOG("BEFORE snapshot taken");
    notify("Hair Diff: BEFORE captured! Change hair now, then trigger.");

    // Wait for trigger file or kill
    LOG("Waiting for /data/hair_trigger ...");
    for (;;) {
        if (should_stop()) { LOG("killed"); notify("Hair Diff: stopped."); goto done; }
        if (access(TRIGGER_FILE, F_OK) == 0) break;
        usleep(500000);
    }
    unlink(TRIGGER_FILE);

    // Take AFTER snapshot
    take_snap(&snap_after);
    LOG("\nAFTER snapshot taken");
    notify("Hair Diff: AFTER captured! Analyzing...");

    // Diff
    LOG("\n========== DIFF: BEFORE vs AFTER ==========");
    diff_snaps(&snap_before, &snap_after);

    notify("Hair Diff: done! Check logs.");

done:
    unlink(KILL_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
