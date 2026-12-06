// hair_geo.c — Targeted geometry extraction from hair drawable.
// Reads the geometry entry array at drawable+0xC0, then dumps raw bytes
// from each entry's index buffer (ptr_A) and vertex buffer (ptr_B) addresses.
// Also probes surrounding memory at the buffer addresses to find format descriptors.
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
#define LOG_FILE     "/data/hair_geo.log"
#define KILL_FILE    "/data/hair_geo.stop"
#define DUMP_DIR     "/data/hair_geo_dump"
#define DRW_VT_RVA   0xa3b8628u
#define ACTIVE_VT_RVA 0xa15c0b0u
#define NUM_BLOCKS   12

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

static void dump_file(const char *name, const void *data, size_t len) {
    char path[256];
    snprintf(path, sizeof path, DUMP_DIR "/%s", name);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(data, 1, len, f); fclose(f); }
}

static void dump_hex_line(const uint8_t *data, size_t len, size_t offset) {
    char line[256];
    int pos = snprintf(line, sizeof line, "  +%04zx:", offset);
    for (size_t i = 0; i < len && i < 32; i++)
        pos += snprintf(line + pos, sizeof(line) - pos, " %02x", data[i]);
    LOG("%s", line);
}

static void try_decode_verts(uint64_t addr, int count, const char *label) {
    // Try multiple strides to find meaningful vertex data
    int strides[] = {12, 16, 20, 24, 28, 32, 36, 40, 48, 64};
    int num_strides = sizeof(strides)/sizeof(strides[0]);

    // Read a larger chunk — up to 64KB
    size_t max_read = (size_t)count * 64;
    if (max_read > 65536) max_read = 65536;
    if (max_read < 4096) max_read = 4096;
    uint8_t *buf = malloc(max_read);
    if (!buf) return;

    if (rd(addr, buf, max_read)) {
        LOG("  [%s] FAILED to read %zu bytes at 0x%llx", label, max_read, (unsigned long long)addr);
        free(buf);
        return;
    }

    // Dump first 128 bytes as hex
    LOG("  [%s] First 128 bytes at 0x%llx:", label, (unsigned long long)addr);
    for (int i = 0; i < 128 && (size_t)i < max_read; i += 16)
        dump_hex_line(buf + i, 16, i);

    // Try each stride — look for float triplets that could be positions
    for (int si = 0; si < num_strides; si++) {
        int stride = strides[si];
        int valid_positions = 0;
        int total_checked = 0;

        for (int v = 0; v < count && (size_t)((v+1) * stride) <= max_read; v++) {
            float x, y, z;
            memcpy(&x, buf + v * stride, 4);
            memcpy(&y, buf + v * stride + 4, 4);
            memcpy(&z, buf + v * stride + 8, 4);

            total_checked++;
            if (x > -100.0f && x < 100.0f &&
                y > -100.0f && y < 100.0f &&
                z > -100.0f && z < 100.0f &&
                (x != 0.0f || y != 0.0f || z != 0.0f))
                valid_positions++;
        }

        if (total_checked > 3 && valid_positions > total_checked / 2) {
            LOG("  [%s] stride=%d: %d/%d valid position floats!", label, stride, valid_positions, total_checked);
            // Show first 5 vertices
            for (int v = 0; v < 5 && (size_t)((v+1) * stride) <= max_read; v++) {
                float x, y, z;
                memcpy(&x, buf + v * stride, 4);
                memcpy(&y, buf + v * stride + 4, 4);
                memcpy(&z, buf + v * stride + 8, 4);
                LOG("    v[%d]: %.4f %.4f %.4f", v, x, y, z);
            }
        }
    }

    // Also try half-float (16-bit float) positions
    for (int si = 0; si < 5; si++) {
        int strides_hf[] = {8, 12, 16, 20, 24};
        int stride = strides_hf[si];
        int valid = 0, total = 0;

        for (int v = 0; v < count && (size_t)((v+1) * stride) <= max_read; v++) {
            uint16_t hx, hy, hz;
            memcpy(&hx, buf + v * stride, 2);
            memcpy(&hy, buf + v * stride + 2, 2);
            memcpy(&hz, buf + v * stride + 4, 2);
            // Convert half to float (rough check: exponent not all 1s or 0s)
            int ex = (hx >> 10) & 0x1f;
            int ey = (hy >> 10) & 0x1f;
            int ez = (hz >> 10) & 0x1f;
            total++;
            if (ex > 0 && ex < 31 && ey > 0 && ey < 31 && ez > 0 && ez < 31)
                valid++;
        }
        if (total > 3 && valid > total / 2)
            LOG("  [%s] half-float stride=%d: %d/%d valid!", label, stride, valid, total);
    }

    // Dump the raw data
    char fname[64];
    snprintf(fname, sizeof fname, "%s_raw.bin", label);
    dump_file(fname, buf, max_read);
    LOG("  [%s] dumped %zu bytes to %s", label, max_read, fname);

    free(buf);
}

static void try_decode_indices(uint64_t addr, int tri_count, const char *label) {
    int idx_count = tri_count * 3;
    // Try uint16 indices first
    size_t sz16 = idx_count * 2;
    size_t sz32 = idx_count * 4;
    size_t max_read = sz32 > 4096 ? sz32 : 4096;
    uint8_t *buf = malloc(max_read);
    if (!buf) return;

    if (rd(addr, buf, max_read)) {
        LOG("  [%s] FAILED to read at 0x%llx", label, (unsigned long long)addr);
        free(buf);
        return;
    }

    LOG("  [%s] First 64 bytes at 0x%llx:", label, (unsigned long long)addr);
    for (int i = 0; i < 64 && (size_t)i < max_read; i += 16)
        dump_hex_line(buf + i, 16, i);

    // Check uint16 indices
    uint16_t max16 = 0;
    int valid16 = 1;
    for (int i = 0; i < idx_count && (size_t)((i+1)*2) <= max_read; i++) {
        uint16_t idx;
        memcpy(&idx, buf + i * 2, 2);
        if (idx > max16) max16 = idx;
        if (idx > 65000) { valid16 = 0; break; }
    }
    LOG("  [%s] as uint16: max_index=%u valid=%d (implies %u+ vertices)", label, max16, valid16, max16+1);

    // Check uint32 indices
    uint32_t max32 = 0;
    int valid32 = 1;
    for (int i = 0; i < idx_count && (size_t)((i+1)*4) <= max_read; i++) {
        uint32_t idx;
        memcpy(&idx, buf + i * 4, 4);
        if (idx > max32) max32 = idx;
        if (idx > 100000) { valid32 = 0; break; }
    }
    LOG("  [%s] as uint32: max_index=%u valid=%d", label, max32, valid32);

    char fname[64];
    snprintf(fname, sizeof fname, "%s_raw.bin", label);
    dump_file(fname, buf, max_read);

    free(buf);
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(KILL_FILE);
    mkdir(DUMP_DIR, 0777);
    LOG("hair_geo starting");
    notify("Hair Geo: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); notify("Hair Geo: no game!"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); notify("Hair Geo: no ped!"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // Find hair drawable — scan blocks for active ones, pick Block 3 or first with data=0
    uint64_t hair_drw = 0;
    int hair_blk = -1;
    for (int b = 0; b < NUM_BLOCKS; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt)) continue;
        uint64_t vt_rva = vt - g_base;
        if (vt_rva != ACTIVE_VT_RVA) continue;

        uint64_t drw = rq(blk + 0x20);
        if (!is_ptr(drw)) continue;
        uint64_t drw_vt = rq(drw);
        if (!is_ptr(drw_vt)) continue;
        uint64_t drw_vt_rva = drw_vt - g_base;
        if (drw_vt_rva != DRW_VT_RVA) continue;

        uint64_t data = rq(blk + 0xD8);
        LOG("Block %d: active, drw=0x%llx, data=0x%llx", b, (unsigned long long)drw, (unsigned long long)data);
        if (data == 0 && hair_drw == 0) {
            hair_drw = drw;
            hair_blk = b;
        }
    }

    if (!hair_drw) {
        LOG("No hair drawable found (no block with data=0)");
        // Fall back: use the drawable that appears most unique
        // Try block 3 specifically
        uint64_t blk3 = ped + 3 * 0x100;
        hair_drw = rq(blk3 + 0x20);
        hair_blk = 3;
        if (!is_ptr(hair_drw)) {
            LOG("Block 3 drawable invalid either");
            notify("Hair Geo: no hair found!");
            goto done;
        }
    }
    LOG("\nUsing Block %d drawable @ 0x%llx", hair_blk, (unsigned long long)hair_drw);

    // Read drawable header
    uint8_t drw_hdr[0x200];
    if (rd(hair_drw, drw_hdr, sizeof drw_hdr)) {
        LOG("Can't read drawable header"); goto done;
    }

    // Parse key pointers from drawable header
    uint64_t ptr_c0, ptr_d0;
    memcpy(&ptr_c0, drw_hdr + 0xC0, 8);
    memcpy(&ptr_d0, drw_hdr + 0xD0, 8);
    uint8_t count_c0 = drw_hdr[0xC8]; // LOD0 geometry count
    uint8_t count_d0 = drw_hdr[0xD8]; // LOD1 geometry count

    LOG("drw+0xC0 (LOD0): ptr=0x%llx count=%d", (unsigned long long)ptr_c0, count_c0);
    LOG("drw+0xD0 (LOD1): ptr=0x%llx count=%d", (unsigned long long)ptr_d0, count_d0);

    if (!is_ptr(ptr_c0) || count_c0 == 0 || count_c0 > 32) {
        LOG("LOD0 pointer or count invalid");
        notify("Hair Geo: bad LOD0!");
        goto done;
    }

    // Read the LOD0 geometry entry array (0x40 bytes per entry)
    size_t geo_arr_sz = (size_t)count_c0 * 0x40;
    uint8_t *geo_arr = malloc(geo_arr_sz);
    if (!geo_arr) goto done;

    if (rd(ptr_c0, geo_arr, geo_arr_sz)) {
        LOG("Can't read geometry array");
        free(geo_arr);
        goto done;
    }

    LOG("\n=== LOD0 GEOMETRY ENTRIES (%d) ===", count_c0);

    // Also read the full geometry entry struct for analysis
    // Before the entry array, there might be a vertex buffer descriptor
    // Let's probe 256 bytes BEFORE ptr_c0 for context
    uint8_t pre_buf[256];
    if (!rd(ptr_c0 - 256, pre_buf, 256)) {
        LOG("\nPre-array context (256 bytes before LOD0 array):");
        for (int i = 0; i < 256; i += 16)
            dump_hex_line(pre_buf + i, 16, i);
    }

    for (int e = 0; e < count_c0; e++) {
        uint8_t *entry = geo_arr + e * 0x40;

        uint16_t count_val;
        memcpy(&count_val, entry + 0x0E, 2);
        uint16_t val_10;
        memcpy(&val_10, entry + 0x10, 2);
        uint64_t ptr_a, ptr_b;
        memcpy(&ptr_a, entry + 0x18, 8);
        memcpy(&ptr_b, entry + 0x28, 8);

        LOG("\n--- Geometry Entry %d ---", e);
        LOG("  count=%u (0x%04x)  val_10=0x%04x", count_val, count_val, val_10);
        LOG("  ptr_A (idx?): 0x%llx", (unsigned long long)ptr_a);
        LOG("  ptr_B (vtx?): 0x%llx", (unsigned long long)ptr_b);

        // Dump entire entry as hex
        dump_hex_line(entry, 16, 0);
        dump_hex_line(entry + 16, 16, 16);
        dump_hex_line(entry + 32, 16, 32);
        dump_hex_line(entry + 48, 16, 48);

        if (is_ptr(ptr_a)) {
            char label[32];
            snprintf(label, sizeof label, "e%d_idxA", e);
            try_decode_indices(ptr_a, count_val, label);

            // Also probe the memory around ptr_a for a vertex buffer descriptor
            // Read 128 bytes BEFORE the data pointer — there might be a header
            uint8_t pre[128];
            if (!rd(ptr_a - 128, pre, 128)) {
                LOG("  Pre-ptr_A header (-128 bytes):");
                for (int i = 64; i < 128; i += 16)
                    dump_hex_line(pre + i, 16, i - 128);
            }
        }

        if (is_ptr(ptr_b)) {
            char label[32];
            snprintf(label, sizeof label, "e%d_vtxB", e);
            try_decode_verts(ptr_b, count_val * 3, label);

            // Probe before vertex buffer for descriptor
            uint8_t pre[256];
            if (!rd(ptr_b - 256, pre, 256)) {
                LOG("  Pre-ptr_B header (-256 bytes):");
                for (int i = 128; i < 256; i += 16)
                    dump_hex_line(pre + i, 16, i - 256);
            }
        }

        if (e >= 3) {
            LOG("  (skipping detailed dump for entries 4+, same pattern)");
            break;
        }
    }

    // Also dump the drw+0x08 structure more deeply — read it and follow
    // its sub-pointers to find vertex format declarations
    uint64_t ptr_08;
    memcpy(&ptr_08, drw_hdr + 0x08, 8);
    if (is_ptr(ptr_08)) {
        LOG("\n=== SHADER GROUP / GEOM COLLECTION @ 0x%llx ===", (unsigned long long)ptr_08);
        uint8_t sg[512];
        if (!rd(ptr_08, sg, 512)) {
            // Look for interesting fields
            uint32_t cnt;
            memcpy(&cnt, sg + 0x10, 4);
            LOG("  count at +0x10: %u", cnt);

            // The structure at +0xD0 might be vertex buffer format descriptor
            uint64_t vb_desc;
            memcpy(&vb_desc, sg + 0xD0, 8);
            LOG("  +D0 ptr: 0x%llx", (unsigned long long)vb_desc);

            uint32_t stride_val, size_val;
            memcpy(&stride_val, sg + 0xD8, 4);
            memcpy(&size_val, sg + 0xDC, 4);
            LOG("  +D8: 0x%x (%u)  +DC: 0x%x (%u)", stride_val, stride_val, size_val, size_val);

            // Read the vertex format descriptor if it's a pointer
            if (is_ptr(vb_desc)) {
                uint8_t vfd[256];
                if (!rd(vb_desc, vfd, 256)) {
                    LOG("  Vertex format descriptor:");
                    for (int i = 0; i < 128; i += 16)
                        dump_hex_line(vfd + i, 16, i);
                }
            }

            // Check the sub-object at +0x20 (geometry model)
            uint64_t model_ptr;
            memcpy(&model_ptr, sg + 0x20, 8);
            if (is_ptr(model_ptr)) {
                LOG("\n  Model at +0x20: 0x%llx", (unsigned long long)model_ptr);
                uint8_t model[512];
                if (!rd(model_ptr, model, 512)) {
                    LOG("  Model structure:");
                    for (int i = 0; i < 256; i += 16)
                        dump_hex_line(model + i, 16, i);

                    // Look for vertex buffer pointer in the model
                    // In RAGE: model -> geometries[] -> vertexBuffer -> data
                    for (int off = 0; off < 256; off += 8) {
                        uint64_t p;
                        memcpy(&p, model + off, 8);
                        if (is_ptr(p) && p != model_ptr && p != ptr_08) {
                            uint64_t pvt = rq(p);
                            LOG("  model+%04x -> 0x%llx (vt RVA: 0x%llx)",
                                off, (unsigned long long)p,
                                is_ptr(pvt) ? (unsigned long long)(pvt - g_base) : 0ull);
                        }
                    }
                }
            }
        }
    }

    // Look at the drawable's internal structure for vertex buffer refs
    // Check drw+0x1C0 which had a pointer in the original dump
    uint64_t ptr_1c0;
    memcpy(&ptr_1c0, drw_hdr + 0x1C0, 8);
    if (is_ptr(ptr_1c0)) {
        LOG("\n=== drw+0x1C0: 0x%llx ===", (unsigned long long)ptr_1c0);
        uint8_t vbuf[512];
        if (!rd(ptr_1c0, vbuf, 512)) {
            LOG("  Structure:");
            for (int i = 0; i < 256; i += 16)
                dump_hex_line(vbuf + i, 16, i);
        }
    }

    notify("Hair Geo: done! %d entries found", count_c0);
    LOG("\n=== HAIR GEO COMPLETE ===");

done:
    unlink(KILL_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
