// hair_vtx.c — Read actual vertex data from model+0x90 buffer descriptors
// and also try re-reading LOD0 geometry entries via a fresh drawable walk.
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
#define LOG_FILE     "/data/hair_vtx.log"
#define DUMP_DIR     "/data/hair_vtx_dump"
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

static void dump_file(const char *name, const void *data, size_t len) {
    char path[256];
    snprintf(path, sizeof path, DUMP_DIR "/%s", name);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(data, 1, len, f); fclose(f); }
}

static void dump_hex_range(const uint8_t *data, size_t offset, size_t len) {
    for (size_t i = offset; i < offset + len && i < offset + 256; i += 16) {
        char line[128]; int pos = snprintf(line, sizeof line, "  +%04zx:", i);
        for (size_t j = 0; j < 16 && i+j < offset + len; j++)
            pos += snprintf(line+pos, sizeof(line)-pos, " %02x", data[i+j]);
        LOG("%s", line);
    }
}

static void analyze_16byte_entries(const uint8_t *data, size_t count) {
    int nonzero = 0, root_entries = 0;
    uint16_t max_id = 0;

    for (size_t i = 0; i < count; i++) {
        const uint8_t *e = data + i * 16;
        uint32_t w0, w1, w2, w3;
        memcpy(&w0, e + 0, 4);
        memcpy(&w1, e + 4, 4);
        memcpy(&w2, e + 8, 4);
        memcpy(&w3, e + 12, 4);
        if (w0 || w1 || w2 || w3) nonzero++;
        // Check for root marker (0x1a in mid_byte of w0)
        uint8_t mid = (w0 >> 8) & 0xFF;
        if (mid == 0x1a) {
            root_entries++;
            uint8_t lo = w0 & 0xFF;
            if (lo > max_id) max_id = lo;
        }
    }
    LOG("  Total entries: %zu, Non-zero: %d, Root entries (0x1a): %d, Max strand ID: %u",
        count, nonzero, root_entries, (unsigned)max_id);

    // Dump first 10 and last 5 non-zero entries
    LOG("  First non-zero entries:");
    int shown = 0;
    for (size_t i = 0; i < count && shown < 10; i++) {
        const uint8_t *e = data + i * 16;
        uint32_t w0, w1, w2, w3;
        memcpy(&w0, e + 0, 4);
        memcpy(&w1, e + 4, 4);
        memcpy(&w2, e + 8, 4);
        memcpy(&w3, e + 12, 4);
        if (w0 || w1 || w2 || w3) {
            LOG("    [%zu] w0=%08x w1=%08x w2=%08x w3=%08x", i, w0, w1, w2, w3);
            shown++;
        }
    }
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    mkdir(DUMP_DIR, 0777);
    LOG("hair_vtx starting");
    notify("Hair Vtx: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }

    // Find hair block — scan ALL active blocks, pick one with data=0 or fallback
    uint64_t hair_drw = 0;
    int hair_blk = -1;
    for (int b = 0; b < 12; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint64_t drw = rq(blk + 0x20);
        if (!is_ptr(drw)) continue;
        uint64_t data = rq(blk + 0xD8);
        LOG("Block %d: active, drw=0x%llx, data=0x%llx",
            b, (unsigned long long)drw, (unsigned long long)data);
        if (data == 0 && !hair_drw) { hair_drw = drw; hair_blk = b; }
    }
    if (!hair_drw) {
        // Try ALL active blocks - read drw+0xC0 to find one with geometry
        for (int b = 0; b < 12; b++) {
            uint64_t blk = ped + (uint64_t)b * 0x100;
            uint64_t vt = rq(blk);
            if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
            uint64_t drw = rq(blk + 0x20);
            if (!is_ptr(drw)) continue;
            // Check if drw+0xC0 has a valid pointer AND count > 0
            uint64_t lod0 = rq(drw + 0xC0);
            uint8_t cnt = 0;
            rd(drw + 0xC8, &cnt, 1);
            LOG("  Block %d drw+0xC0=0x%llx cnt=%d", b, (unsigned long long)lod0, cnt);
            if (is_ptr(lod0) && cnt > 0 && cnt < 32) {
                hair_drw = drw; hair_blk = b;
                LOG("  -> Using block %d (has LOD0 geometry)", b);
                break;
            }
        }
    }
    if (!hair_drw) {
        hair_drw = rq(ped + 3 * 0x100 + 0x20);
        hair_blk = 3;
        LOG("Final fallback to block 3: drw=0x%llx", (unsigned long long)hair_drw);
    }
    LOG("Selected block %d, drw=0x%llx", hair_blk, (unsigned long long)hair_drw);

    // Read drawable header
    uint8_t drw_hdr[0x200];
    if (rd(hair_drw, drw_hdr, sizeof drw_hdr)) { LOG("Can't read drawable"); goto done; }

    // Dump drawable bbox for position decoding
    LOG("\n=== DRAWABLE BOUNDING BOX ===");
    for (int off = 0x20; off <= 0x4C; off += 4) {
        float f;
        memcpy(&f, drw_hdr + off, 4);
        LOG("  drw+0x%02x = %f", off, (double)f);
    }

    // Check LOD0
    uint64_t lod0_ptr;
    memcpy(&lod0_ptr, drw_hdr + 0xC0, 8);
    uint8_t lod0_cnt = drw_hdr[0xC8];
    LOG("\nLOD0: ptr=0x%llx cnt=%d", (unsigned long long)lod0_ptr, lod0_cnt);

    // === METHOD 1: Read from LOD0 geometry entries (if available) ===
    if (is_ptr(lod0_ptr) && lod0_cnt > 0 && lod0_cnt < 32) {
        LOG("\n=== METHOD 1: LOD0 GEOMETRY ENTRIES ===");
        uint8_t geo_all[0x40 * 32];
        rd(lod0_ptr, geo_all, lod0_cnt * 0x40);

        for (int e = 0; e < lod0_cnt; e++) {
            uint8_t *entry = geo_all + e * 0x40;
            uint64_t ptr_b;
            uint16_t count_val, stride_val;
            memcpy(&ptr_b, entry + 0x28, 8);
            memcpy(&count_val, entry + 0x0E, 2);
            memcpy(&stride_val, entry + 0x22, 2);

            LOG("\nEntry %d: count=%u stride=%u ptr_B=0x%llx",
                e, count_val, stride_val, (unsigned long long)ptr_b);

            if (!is_ptr(ptr_b) || count_val == 0 || stride_val == 0) continue;

            size_t buf_sz = (size_t)count_val * stride_val;
            if (buf_sz > 128 * 1024) buf_sz = 128 * 1024;
            uint8_t *vbuf = malloc(buf_sz);
            if (!vbuf) continue;

            if (!rd(ptr_b, vbuf, buf_sz)) {
                char fname[64];
                snprintf(fname, sizeof fname, "lod0_e%d_vtx.bin", e);
                dump_file(fname, vbuf, buf_sz);
                LOG("  Dumped %zu bytes to %s", buf_sz, fname);
                if (stride_val == 16)
                    analyze_16byte_entries(vbuf, buf_sz / 16);
                else {
                    LOG("  First 128 bytes:");
                    dump_hex_range(vbuf, 0, 128);
                }
            }
            free(vbuf);
        }
    }

    // === METHOD 2: Read from model+0x90 buffer descriptors ===
    LOG("\n\n=== METHOD 2: MODEL BUFFER DESCRIPTORS ===");
    uint64_t ptr_08;
    memcpy(&ptr_08, drw_hdr + 0x08, 8);
    if (!is_ptr(ptr_08)) { LOG("drw+0x08 invalid"); goto skip_m2; }

    uint8_t sg[256];
    if (rd(ptr_08, sg, 256)) { LOG("Can't read shader group"); goto skip_m2; }

    uint64_t model_ptr;
    memcpy(&model_ptr, sg + 0x20, 8);
    if (!is_ptr(model_ptr)) { LOG("model ptr invalid"); goto skip_m2; }

    uint8_t model[256];
    if (rd(model_ptr, model, 256)) { LOG("Can't read model"); goto skip_m2; }

    uint64_t buf_desc_ptr;
    memcpy(&buf_desc_ptr, model + 0x90, 8);
    LOG("model+0x90 (buf desc array) = 0x%llx", (unsigned long long)buf_desc_ptr);

    if (!is_ptr(buf_desc_ptr)) goto skip_m2;

    // Read the buffer descriptor array — each entry is 0x40 bytes
    uint8_t desc_arr[0x40 * 8]; // up to 8 entries
    if (rd(buf_desc_ptr, desc_arr, sizeof desc_arr)) { LOG("Can't read descriptors"); goto skip_m2; }

    // Parse entries until we hit zeros
    for (int e = 0; e < 8; e++) {
        uint8_t *d = desc_arr + e * 0x40;
        uint32_t type_a, type_b;
        uint64_t data_ptr;
        uint32_t data_sz, stride;

        memcpy(&type_a, d + 0x00, 4);
        memcpy(&type_b, d + 0x04, 4);
        memcpy(&data_ptr, d + 0x08, 8);
        memcpy(&data_sz, d + 0x10, 4);
        memcpy(&stride, d + 0x14, 4);

        if (!type_a && !type_b && !data_ptr) break; // end of array

        LOG("\nDesc[%d]: typeA=%u typeB=%u ptr=0x%llx size=%u stride=%u",
            e, type_a, type_b, (unsigned long long)data_ptr, data_sz, stride);

        // Dump the full descriptor
        LOG("  Full descriptor:");
        dump_hex_range(d, 0, 0x40);

        if (!is_ptr(data_ptr) || !data_sz || data_sz > 256*1024) continue;

        uint8_t *vbuf = malloc(data_sz);
        if (!vbuf) continue;

        if (!rd(data_ptr, vbuf, data_sz)) {
            char fname[64];
            snprintf(fname, sizeof fname, "mdesc%d_buf.bin", e);
            dump_file(fname, vbuf, data_sz);
            LOG("  Dumped %u bytes to %s", data_sz, fname);

            if (stride == 16)
                analyze_16byte_entries(vbuf, data_sz / 16);
            else if (stride > 0) {
                LOG("  First 128 bytes (stride=%u):", stride);
                dump_hex_range(vbuf, 0, 128);
            }
        } else {
            LOG("  FAILED to read buffer data at 0x%llx", (unsigned long long)data_ptr);
        }
        free(vbuf);
    }

skip_m2:

    // === METHOD 3: Try model+0x70 objects — these may be vertex declarations ===
    LOG("\n\n=== METHOD 3: MODEL+0x70 VERTEX DECLARATIONS ===");
    uint64_t vdecl_ptr;
    memcpy(&vdecl_ptr, model + 0x70, 8);
    if (is_ptr(vdecl_ptr)) {
        // Read 2KB - this had interesting repeating structures
        uint8_t vdecl[2048];
        if (!rd(vdecl_ptr, vdecl, sizeof vdecl)) {
            // Look for entries that contain size/offset/type info
            // Pattern: ptr, ptr, ptr, ptr, ptr, ptr, ptr, 0, RVA, ptr, 0, 0xFFFF, counts, 0, 0, counts...
            // Each entry seems to be 0xC0 bytes
            for (int e = 0; e < 3; e++) {
                int off = e * 0xC0;
                if (off + 0xC0 > 2048) break;
                uint32_t rva_val;
                memcpy(&rva_val, vdecl + off + 0x40, 4);
                LOG("  VDecl[%d]+0x40 = 0x%08x", e, rva_val);
                // Print key fields
                uint64_t p1, p2;
                memcpy(&p1, vdecl + off + 0x48, 8);
                memcpy(&p2, vdecl + off + 0x68, 8);
                LOG("  VDecl[%d]+0x48 = 0x%llx, +0x68 = 0x%llx",
                    e, (unsigned long long)p1, (unsigned long long)p2);
            }
        }
    }

    // === METHOD 4: Scan ALL active blocks for ANY with valid LOD0 ===
    LOG("\n\n=== METHOD 4: SCAN ALL BLOCKS FOR GEOMETRY ===");
    for (int b = 0; b < 12; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint64_t drw = rq(blk + 0x20);
        if (!is_ptr(drw)) continue;

        uint64_t lod0 = rq(drw + 0xC0);
        uint8_t cnt = 0;
        rd(drw + 0xC8, &cnt, 1);

        if (is_ptr(lod0) && cnt > 0 && cnt < 32) {
            LOG("Block %d: has LOD0! ptr=0x%llx cnt=%d", b, (unsigned long long)lod0, cnt);

            // Read first geometry entry
            uint8_t geo[0x40];
            rd(lod0, geo, 0x40);
            uint64_t ptr_b;
            uint16_t cv, sv;
            memcpy(&ptr_b, geo + 0x28, 8);
            memcpy(&cv, geo + 0x0E, 2);
            memcpy(&sv, geo + 0x22, 2);
            LOG("  Entry 0: count=%u stride=%u ptr_B=0x%llx", cv, sv, (unsigned long long)ptr_b);

            if (is_ptr(ptr_b) && cv && sv) {
                size_t sz = (size_t)cv * sv;
                if (sz > 128*1024) sz = 128*1024;
                uint8_t *vbuf = malloc(sz);
                if (vbuf && !rd(ptr_b, vbuf, sz)) {
                    char fname[64];
                    snprintf(fname, sizeof fname, "blk%d_e0_vtx.bin", b);
                    dump_file(fname, vbuf, sz);
                    LOG("  Dumped %zu bytes to %s", sz, fname);
                    if (sv == 16) analyze_16byte_entries(vbuf, sz / 16);
                }
                free(vbuf);
            }
        }
    }

    notify("Hair Vtx: done!");
    LOG("\n=== HAIR VTX COMPLETE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
