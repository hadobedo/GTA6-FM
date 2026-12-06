// hair_id.c — Identify hair block by scanning all ped component slots
// and checking drawable properties, skeleton presence, and shader hashes.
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
#define LOG_FILE     "/data/hair_id.log"
#define ACTIVE_VT_RVA 0xa15c0b0u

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

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_id starting");
    notify("Hair ID: scanning blocks...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx\n", (unsigned long long)ped);

    for (int b = 0; b < 16; b++) {  // scan 16 slots, not just 12
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt)) {
            LOG("Block %2d: vtable=0x%llx (invalid)", b, (unsigned long long)vt);
            continue;
        }
        uint64_t vt_rva = vt - g_base;

        uint64_t ent = rq(blk + 0x10);
        uint64_t drw = rq(blk + 0x20);
        uint64_t skel = rq(blk + 0x28);
        uint64_t comp = rq(blk + 0x38);
        uint64_t data = rq(blk + 0xD8);

        int active = (vt_rva == ACTIVE_VT_RVA);

        LOG("Block %2d: vt_rva=0x%llx %s", b,
            (unsigned long long)vt_rva, active ? "[ACTIVE]" : "[inactive]");
        LOG("  entity=0x%llx drawable=0x%llx skeleton=0x%llx",
            (unsigned long long)ent, (unsigned long long)drw, (unsigned long long)skel);
        LOG("  component=0x%llx data=0x%llx",
            (unsigned long long)comp, (unsigned long long)data);

        if (!active || !is_ptr(drw)) { LOG(""); continue; }

        // Read drawable header
        uint8_t dh[0x200];
        if (rd(drw, dh, sizeof dh)) { LOG("  (can't read drawable)\n"); continue; }

        uint64_t drw_vt;
        memcpy(&drw_vt, dh, 8);
        LOG("  drw vtable RVA: 0x%llx", is_ptr(drw_vt) ? (unsigned long long)(drw_vt - g_base) : 0ull);

        // Check bounding box (hair is typically small and centered around head)
        float bbcx, bbcy, bbcz, bbr;
        memcpy(&bbcx, dh + 0x20, 4);
        memcpy(&bbcy, dh + 0x24, 4);
        memcpy(&bbcz, dh + 0x28, 4);
        memcpy(&bbr, dh + 0x2C, 4);
        float bbminx, bbminy, bbminz;
        memcpy(&bbminx, dh + 0x30, 4);
        memcpy(&bbminy, dh + 0x34, 4);
        memcpy(&bbminz, dh + 0x38, 4);
        float bbmaxx, bbmaxy, bbmaxz;
        memcpy(&bbmaxx, dh + 0x40, 4);
        memcpy(&bbmaxy, dh + 0x44, 4);
        memcpy(&bbmaxz, dh + 0x48, 4);
        LOG("  bbox center: (%.3f, %.3f, %.3f) r=%.3f",
            (double)bbcx, (double)bbcy, (double)bbcz, (double)bbr);
        LOG("  bbox min: (%.3f, %.3f, %.3f)",
            (double)bbminx, (double)bbminy, (double)bbminz);
        LOG("  bbox max: (%.3f, %.3f, %.3f)",
            (double)bbmaxx, (double)bbmaxy, (double)bbmaxz);

        // Check LOD0 geometry
        uint64_t lod0;
        memcpy(&lod0, dh + 0xC0, 8);
        uint8_t lod0_cnt = dh[0xC8];
        uint64_t lod1;
        memcpy(&lod1, dh + 0xD0, 8);
        uint8_t lod1_cnt = dh[0xD8];
        LOG("  LOD0: ptr=0x%llx cnt=%d  LOD1: ptr=0x%llx cnt=%d",
            (unsigned long long)lod0, lod0_cnt,
            (unsigned long long)lod1, lod1_cnt);

        // Read first material hash to identify shader type
        uint64_t mat_arr;
        memcpy(&mat_arr, dh + 0x1C0, 8);
        if (is_ptr(mat_arr)) {
            uint8_t mat[0x20];
            if (!rd(mat_arr, mat, sizeof mat)) {
                uint64_t mat_ptr;
                memcpy(&mat_ptr, mat, 8);
                if (is_ptr(mat_ptr)) {
                    uint8_t mat_data[16];
                    if (!rd(mat_ptr, mat_data, 16)) {
                        uint64_t shader_vt;
                        memcpy(&shader_vt, mat_data, 8);
                        uint32_t shader_hash;
                        memcpy(&shader_hash, mat_data + 8, 4);
                        LOG("  shader vt_rva=0x%llx hash=0x%08x",
                            is_ptr(shader_vt) ? (unsigned long long)(shader_vt - g_base) : 0ull,
                            shader_hash);
                    }
                }
            }
        }

        // Check shader group for model info
        uint64_t sg_ptr;
        memcpy(&sg_ptr, dh + 0x08, 8);
        if (is_ptr(sg_ptr)) {
            uint8_t sg[64];
            if (!rd(sg_ptr, sg, 64)) {
                uint64_t sg_vt;
                memcpy(&sg_vt, sg, 8);
                LOG("  shader_group vt_rva=0x%llx",
                    is_ptr(sg_vt) ? (unsigned long long)(sg_vt - g_base) : 0ull);
            }
        }

        // Check skeleton bone count
        if (is_ptr(skel)) {
            uint8_t sk[0x40];
            if (!rd(skel, sk, sizeof sk)) {
                uint64_t sk_vt;
                memcpy(&sk_vt, sk, 8);
                // Try to find bone count at common offsets
                uint16_t bc1, bc2;
                memcpy(&bc1, sk + 0x18, 2);
                memcpy(&bc2, sk + 0x1A, 2);
                LOG("  skeleton vt_rva=0x%llx counts: +18=%d +1A=%d",
                    is_ptr(sk_vt) ? (unsigned long long)(sk_vt - g_base) : 0ull,
                    bc1, bc2);
            }
        }

        // Data obj uniqueness check: data=0 was hair marker
        LOG("  data_obj=0x%llx %s", (unsigned long long)data,
            data == 0 ? "*** HAIR CANDIDATE (data=0) ***" :
            !is_ptr(data) ? "(not a pointer)" : "(has data obj)");

        LOG("");
    }

    notify("Hair ID: done!");
    LOG("=== DONE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
