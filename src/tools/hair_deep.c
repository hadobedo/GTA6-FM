// hair_deep.c — Follow pointer chains from geometry entries and model structure
// to find actual hair vertex/index data.
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#define TITLE        "PPSA38500"
#define BASE         0x400000ull
#define RVA_PED      0xDCDBCB0u
#define LOG_FILE     "/data/hair_deep.log"
#define KILL_FILE    "/data/hair_deep.stop"
#define DUMP_DIR     "/data/hair_deep_dump"
#define DRW_VT_RVA   0xa3b8628u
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

static void dump_file(const char *name, const void *data, size_t len) {
    char path[256];
    snprintf(path, sizeof path, DUMP_DIR "/%s", name);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(data, 1, len, f); fclose(f); }
}

static void dump_hex(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i += 16) {
        char line[128]; int pos = snprintf(line, sizeof line, "  +%04zx:", i);
        for (size_t j = 0; j < 16 && i+j < len; j++)
            pos += snprintf(line+pos, sizeof(line)-pos, " %02x", data[i+j]);
        LOG("%s", line);
    }
}

static void probe_addr(uint64_t addr, const char *label, int dump_size) {
    if (!is_ptr(addr)) { LOG("  %s: 0x%llx NOT A PTR", label, (unsigned long long)addr); return; }
    uint8_t *buf = malloc(dump_size);
    if (!buf) return;
    if (rd(addr, buf, dump_size)) {
        LOG("  %s: FAILED to read at 0x%llx", label, (unsigned long long)addr);
        free(buf); return;
    }
    LOG("  %s @ 0x%llx (%d bytes):", label, (unsigned long long)addr, dump_size);
    dump_hex(buf, dump_size < 256 ? dump_size : 256);

    // Find pointers in first 128 bytes
    for (int off = 0; off < 128 && off + 8 <= dump_size; off += 8) {
        uint64_t p;
        memcpy(&p, buf + off, 8);
        if (is_ptr(p) && p != addr) {
            uint64_t pvt = rq(p);
            LOG("    +%04x -> 0x%llx (vt RVA: 0x%llx)", off,
                (unsigned long long)p,
                is_ptr(pvt) ? (unsigned long long)(pvt - g_base) : 0ull);
        }
    }

    // Check for float data
    int float_count = 0;
    for (int off = 0; off + 4 <= dump_size && off < 256; off += 4) {
        float f;
        memcpy(&f, buf + off, 4);
        if (f > -1000.0f && f < 1000.0f && f != 0.0f &&
            !(*(uint32_t*)(buf+off) == 0x80808080 || *(uint32_t*)(buf+off) == 0xFFFFFFFF))
            float_count++;
    }
    if (float_count > 10) LOG("    Found %d float-like values in first 256 bytes", float_count);

    char fname[128];
    snprintf(fname, sizeof fname, "%s.bin", label);
    dump_file(fname, buf, dump_size);
    free(buf);
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(KILL_FILE);
    mkdir(DUMP_DIR, 0777);
    LOG("hair_deep starting");
    notify("Hair Deep: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // Find hair block (data=0, active, drawable vt matches)
    uint64_t hair_drw = 0;
    for (int b = 0; b < 12; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint64_t drw = rq(blk + 0x20);
        if (!is_ptr(drw)) continue;
        uint64_t data = rq(blk + 0xD8);
        if (data == 0) { hair_drw = drw; LOG("Hair block %d, drw=0x%llx", b, (unsigned long long)drw); break; }
    }
    if (!hair_drw) {
        hair_drw = rq(ped + 3 * 0x100 + 0x20);
        LOG("Fallback to block 3: drw=0x%llx", (unsigned long long)hair_drw);
    }
    if (!is_ptr(hair_drw)) { LOG("No drawable"); goto done; }

    // Read drawable header
    uint8_t drw_hdr[0x200];
    if (rd(hair_drw, drw_hdr, sizeof drw_hdr)) { LOG("Can't read drawable"); goto done; }

    // === PART 1: Follow ptr_A[0] from geometry entries ===
    uint64_t ptr_c0;
    memcpy(&ptr_c0, drw_hdr + 0xC0, 8);
    uint8_t cnt_c0 = drw_hdr[0xC8];
    LOG("\n=== PART 1: FOLLOWING ptr_A[0] POINTERS ===");
    LOG("LOD0 array: 0x%llx, count=%d", (unsigned long long)ptr_c0, cnt_c0);

    if (is_ptr(ptr_c0) && cnt_c0 > 0 && cnt_c0 <= 32) {
        // Read first 3 geometry entries
        int max_e = cnt_c0 > 3 ? 3 : cnt_c0;
        uint8_t geo_buf[0x40 * 3];
        rd(ptr_c0, geo_buf, max_e * 0x40);

        for (int e = 0; e < max_e; e++) {
            uint8_t *entry = geo_buf + e * 0x40;
            uint64_t ptr_a;
            uint16_t count_val, batch_count;
            memcpy(&ptr_a, entry + 0x18, 8);
            memcpy(&count_val, entry + 0x0E, 2);
            memcpy(&batch_count, entry + 0x20, 2);

            LOG("\n--- Entry %d: count=%u batches=%u ptr_A=0x%llx ---",
                e, count_val, batch_count, (unsigned long long)ptr_a);

            if (!is_ptr(ptr_a)) continue;

            // Read the pointer(s) at ptr_A
            uint64_t cmd_ptrs[4];
            rd(ptr_a, cmd_ptrs, batch_count > 4 ? 32 : batch_count * 8);

            for (int b = 0; b < batch_count && b < 4; b++) {
                LOG("\n  Batch %d: cmd_ptr=0x%llx", b, (unsigned long long)cmd_ptrs[b]);
                if (!is_ptr(cmd_ptrs[b])) continue;

                // Follow the command pointer — read 512 bytes at the target
                char label[64];
                snprintf(label, sizeof label, "e%d_cmd%d", e, b);
                probe_addr(cmd_ptrs[b], label, 512);

                // Follow first pointer from the command structure
                uint64_t sub_ptr = rq(cmd_ptrs[b]);
                if (is_ptr(sub_ptr)) {
                    snprintf(label, sizeof label, "e%d_cmd%d_sub0", e, b);
                    probe_addr(sub_ptr, label, 512);
                }
                uint64_t sub_ptr2 = rq(cmd_ptrs[b] + 8);
                if (is_ptr(sub_ptr2) && sub_ptr2 != sub_ptr) {
                    snprintf(label, sizeof label, "e%d_cmd%d_sub8", e, b);
                    probe_addr(sub_ptr2, label, 512);
                }
            }

            // Also read actual data after the batch pointers
            size_t data_start = batch_count * 8;
            uint8_t after_ptrs[256];
            if (data_start < 256 && !rd(ptr_a + data_start, after_ptrs, 256)) {
                LOG("\n  Data after batch pointers (ptr_A + 0x%zx):", data_start);
                dump_hex(after_ptrs, 128);
            }
        }
    }

    // === PART 2: Follow model structure pointers ===
    LOG("\n\n=== PART 2: MODEL STRUCTURE INTERNALS ===");
    uint64_t ptr_08;
    memcpy(&ptr_08, drw_hdr + 0x08, 8);
    if (is_ptr(ptr_08)) {
        uint8_t sg[256];
        if (!rd(ptr_08, sg, 256)) {
            uint64_t model_ptr;
            memcpy(&model_ptr, sg + 0x20, 8);
            LOG("ShaderGroup/LOD at 0x%llx, model_ptr=0x%llx",
                (unsigned long long)ptr_08, (unsigned long long)model_ptr);

            if (is_ptr(model_ptr)) {
                uint8_t model[256];
                if (!rd(model_ptr, model, 256)) {
                    // Key model pointers
                    uint64_t ptrs[6];
                    int offsets[] = {0x70, 0x78, 0x80, 0x88, 0x90, 0xB0};
                    for (int i = 0; i < 6; i++) {
                        memcpy(&ptrs[i], model + offsets[i], 8);
                        char label[64];
                        snprintf(label, sizeof label, "model_%04x", offsets[i]);
                        LOG("\nmodel+0x%x = 0x%llx:", offsets[i], (unsigned long long)ptrs[i]);
                        if (is_ptr(ptrs[i]))
                            probe_addr(ptrs[i], label, 1024);
                    }

                    // Model +0xD0 and +0xE8 had interesting pointers
                    for (int off = 0xD0; off <= 0xE8; off += 0x18) {
                        uint64_t p;
                        memcpy(&p, model + off, 8);
                        if (is_ptr(p)) {
                            char label[64];
                            snprintf(label, sizeof label, "model_%04x", off);
                            LOG("\nmodel+0x%x = 0x%llx:", off, (unsigned long long)p);
                            probe_addr(p, label, 512);
                        }
                    }
                }
            }
        }
    }

    // === PART 3: Look at drawable+0x1C0 deeper ===
    LOG("\n\n=== PART 3: drw+0x1C0 MATERIAL/SHADER CHAIN ===");
    uint64_t ptr_1c0;
    memcpy(&ptr_1c0, drw_hdr + 0x1C0, 8);
    if (is_ptr(ptr_1c0)) {
        // This had a repeating 0x20-byte pattern. Follow the first entry's first pointer.
        uint8_t mat_arr[256];
        if (!rd(ptr_1c0, mat_arr, 256)) {
            for (int e = 0; e < 3; e++) {
                uint64_t mat_p;
                memcpy(&mat_p, mat_arr + e * 0x20, 8);
                if (is_ptr(mat_p)) {
                    char label[64];
                    snprintf(label, sizeof label, "mat%d", e);
                    probe_addr(mat_p, label, 512);
                }
            }
        }
    }

    // === PART 4: Scan drawable header for any unexplored pointers ===
    LOG("\n\n=== PART 4: UNEXPLORED DRAWABLE POINTERS ===");
    for (int off = 0; off < 0x200; off += 8) {
        uint64_t p;
        memcpy(&p, drw_hdr + off, 8);
        // Skip known pointers (0x00, 0x08, 0x10, 0xC0, 0xD0, 0x1C0)
        if (off == 0x00 || off == 0x08 || off == 0x10 || off == 0xC0 ||
            off == 0xD0 || off == 0x1C0 || off == 0x1D8 || off == 0x1E8)
            continue;
        if (is_ptr(p)) {
            LOG("drw+0x%03x = 0x%llx (unexplored)", off, (unsigned long long)p);
        }
    }

    notify("Hair Deep: done!");
    LOG("\n=== HAIR DEEP COMPLETE ===");

done:
    unlink(KILL_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
