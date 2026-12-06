// hair_probe.c — Quick probe of all Block data objects to find which one changed.
// Dumps mesh/material pointers from each block's data object.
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

#define TITLE       "PPSA38500"
#define BASE        0x400000ull
#define RVA_PED     0xDCDBCB0u
#define LOG_FILE    "/data/hair_probe.log"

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

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_probe starting");
    notify("Hair Probe: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); notify("Hair Probe: no game!"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); notify("Hair Probe: no ped!"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // Scan ALL 0x100-stride blocks (0 through 7+)
    // Each block: vtable at +0x00, data obj ptr at +0xD8
    // Data obj has mesh at +0xF0, material at +0xF8, counter at +0xD8
    LOG("\n=== ALL BLOCK DATA OBJECTS ===");
    for (int blk = 0; blk < 12; blk++) {
        uint64_t blk_base = ped + (uint64_t)blk * 0x100;
        uint64_t vt = rq(blk_base);
        uint64_t data_ptr = rq(blk_base + 0xD8);

        LOG("\nBlock %d (PED+%04x):", blk, blk * 0x100);
        LOG("  vtable: 0x%llx (RVA: 0x%llx)", (unsigned long long)vt,
            is_ptr(vt) ? (unsigned long long)(vt - g_base) : 0ull);

        if (!data_ptr || !is_ptr(data_ptr)) {
            LOG("  data obj: 0x%llx (not a pointer)", (unsigned long long)data_ptr);
            continue;
        }
        LOG("  data obj: 0x%llx", (unsigned long long)data_ptr);

        // Read the whole data object region around the key offsets
        uint8_t buf[0x100];
        if (rd(data_ptr, buf, 0x100)) { LOG("  (can't read data obj)"); continue; }

        uint64_t mesh, mat, ctr;
        memcpy(&mesh, buf + 0xF0, 8);
        memcpy(&mat, buf + 0xF8, 8);
        memcpy(&ctr, buf + 0xD8, 8);

        LOG("  +D8 counter:  0x%016llx", (unsigned long long)ctr);
        LOG("  +F0 mesh:     0x%016llx %s", (unsigned long long)mesh, is_ptr(mesh) ? "[PTR]" : "");
        LOG("  +F8 material: 0x%016llx %s", (unsigned long long)mat, is_ptr(mat) ? "[PTR]" : "");

        // Also dump +E0 and +E8 in case layout shifted
        uint64_t e0, e8;
        memcpy(&e0, buf + 0xE0, 8);
        memcpy(&e8, buf + 0xE8, 8);
        LOG("  +E0: 0x%016llx %s", (unsigned long long)e0, is_ptr(e0) ? "[PTR]" : "");
        LOG("  +E8: 0x%016llx %s", (unsigned long long)e8, is_ptr(e8) ? "[PTR]" : "");

        // Also check the drawable ptr in the block itself (+0x20)
        uint64_t drw = rq(blk_base + 0x20);
        uint64_t drw_vt = is_ptr(drw) ? rq(drw) : 0;
        LOG("  block+20 drawable: 0x%llx (vt RVA: 0x%llx)",
            (unsigned long long)drw,
            is_ptr(drw_vt) ? (unsigned long long)(drw_vt - g_base) : 0ull);
    }

    notify("Hair Probe: done, check logs");
    LOG("\n=== PROBE COMPLETE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
