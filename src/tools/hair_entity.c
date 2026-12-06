// hair_entity.c — Read entity and surrounding data for all data=0 blocks
// to understand what controls hairstyle selection.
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
#define LOG_FILE     "/data/hair_entity.log"
#define DUMP_DIR     "/data/hair_entity_dump"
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

static void dump_hex(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i += 16) {
        char line[128]; int pos = snprintf(line, sizeof line, "  +%04zx:", i);
        for (size_t j = 0; j < 16 && i+j < len; j++)
            pos += snprintf(line+pos, sizeof(line)-pos, " %02x", data[i+j]);
        LOG("%s", line);
    }
}

static void dump_structure(uint64_t addr, const char *label, int size) {
    if (!is_ptr(addr)) { LOG("  %s: 0x%llx (not a ptr)", label, (unsigned long long)addr); return; }
    uint8_t *buf = malloc(size);
    if (!buf) return;
    if (rd(addr, buf, size)) { LOG("  %s: FAILED read at 0x%llx", label, (unsigned long long)addr); free(buf); return; }

    uint64_t vt;
    memcpy(&vt, buf, 8);
    LOG("\n  %s @ 0x%llx (vt RVA: 0x%llx):", label, (unsigned long long)addr,
        is_ptr(vt) ? (unsigned long long)(vt - g_base) : 0ull);
    dump_hex(buf, size < 256 ? size : 256);

    // List pointers
    for (int off = 0; off < size && off < 256; off += 8) {
        uint64_t p;
        memcpy(&p, buf + off, 8);
        if (is_ptr(p) && p != addr && off > 0) {
            uint64_t pvt = rq(p);
            LOG("    +%04x -> 0x%llx (vt RVA: 0x%llx)", off,
                (unsigned long long)p,
                is_ptr(pvt) ? (unsigned long long)(pvt - g_base) : 0ull);
        }
    }

    char fname[128];
    snprintf(fname, sizeof fname, "%s.bin", label);
    dump_file(fname, buf, size);
    free(buf);
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    mkdir(DUMP_DIR, 0777);
    LOG("hair_entity starting");
    notify("Hair Entity: scanning...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // Also read the ped object itself — it may contain hair style ID
    LOG("\n=== PED OBJECT (first 0x200 bytes around hair-relevant offsets) ===");
    uint8_t ped_data[0x400];
    if (!rd(ped, ped_data, sizeof ped_data)) {
        // Look for small integers that could be style IDs
        LOG("Ped data at key offsets:");
        for (int off = 0xC00; off < 0xD00; off += 4) {
            // These offsets are beyond our read, skip for now
        }
        // Check offsets near the component blocks (before block 0)
        // Actually let's read a wider range
    }

    // Read wider ped data to find style/appearance data
    // The ped object extends before the component blocks
    // Try reading 0x1000 before ped to find appearance data
    uint8_t *ped_wide = malloc(0x2000);
    if (ped_wide && !rd(ped - 0x1000, ped_wide, 0x2000)) {
        LOG("\nSearching for small integers (style IDs) around ped:");
        // Look for interesting patterns in ped-0x100 to ped
        for (int off = 0xF00; off < 0x1000; off += 4) {
            uint32_t v;
            memcpy(&v, ped_wide + off, 4);
            if (v > 0 && v < 256) {
                LOG("  ped-0x%x: %u (0x%x)", 0x1000 - off, v, v);
            }
        }
        // And right after block 15 (ped + 16*0x100 = ped + 0x1000)
        for (int off = 0x1000; off < 0x2000; off += 4) {
            uint32_t v;
            memcpy(&v, ped_wide + off, 4);
            if (v > 0 && v < 256 && off >= 0x1000 && off < 0x1100) {
                LOG("  ped+0x%x: %u (0x%x)", off, v, v);
            }
        }
    }
    free(ped_wide);

    // For each data=0 block, dump full block + entity
    for (int b = 0; b < 16; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint64_t data = rq(blk + 0xD8);
        if (data != 0) continue;

        LOG("\n\n========== BLOCK %d (data=0, HAIR) ==========", b);

        // Dump full block
        uint8_t blk_data[0x100];
        rd(blk, blk_data, 0x100);
        LOG("Full block data:");
        dump_hex(blk_data, 0x100);

        // List all pointers in block
        LOG("\nBlock pointers:");
        for (int off = 0; off < 0x100; off += 8) {
            uint64_t p;
            memcpy(&p, blk_data + off, 8);
            if (is_ptr(p)) {
                uint64_t pvt = rq(p);
                LOG("  blk+%04x = 0x%llx (vt RVA: 0x%llx)", off,
                    (unsigned long long)p,
                    is_ptr(pvt) ? (unsigned long long)(pvt - g_base) : 0ull);
            }
        }

        // Read entity
        uint64_t entity = rq(blk + 0x10);
        if (is_ptr(entity)) {
            char lbl[64];
            snprintf(lbl, sizeof lbl, "blk%d_entity", b);
            dump_structure(entity, lbl, 512);

            // Follow entity's first few pointer fields
            uint8_t ent_buf[256];
            if (!rd(entity, ent_buf, 256)) {
                // Check for style ID / drawable ID in entity
                for (int off = 0x40; off < 0xC0; off += 4) {
                    uint32_t v;
                    memcpy(&v, ent_buf + off, 4);
                    if (v > 0 && v < 1000) {
                        LOG("  entity+0x%02x: small int %u (could be style ID)", off, v);
                    }
                }
            }
        }

        // Read drawable more carefully — check for differences from non-hair blocks
        uint64_t drw = rq(blk + 0x20);
        if (is_ptr(drw)) {
            uint8_t dh[0x200];
            if (!rd(drw, dh, sizeof dh)) {
                // Check if this drawable has any UNIQUE geometry (different from shared LOD0)
                uint64_t lod0;
                memcpy(&lod0, dh + 0xC0, 8);
                uint8_t cnt = dh[0xC8];
                LOG("\n  Drawable 0x%llx: LOD0=0x%llx cnt=%d",
                    (unsigned long long)drw, (unsigned long long)lod0, cnt);

                // Read the first 2 geometry entries and show their vertex counts
                if (is_ptr(lod0) && cnt > 0) {
                    uint8_t geo[0x40 * 7];
                    int max = cnt > 7 ? 7 : cnt;
                    rd(lod0, geo, max * 0x40);
                    int total_verts = 0;
                    for (int e = 0; e < max; e++) {
                        uint16_t cv, sv;
                        uint64_t pb;
                        memcpy(&cv, geo + e * 0x40 + 0x0E, 2);
                        memcpy(&sv, geo + e * 0x40 + 0x22, 2);
                        memcpy(&pb, geo + e * 0x40 + 0x28, 8);
                        total_verts += cv;
                        LOG("    Entry %d: verts=%u stride=%u ptr_B=0x%llx",
                            e, cv, sv, (unsigned long long)pb);
                    }
                    LOG("    Total vertices: %d", total_verts);
                }

                // Check shader/material for hair-specific parameters
                uint64_t mat_arr;
                memcpy(&mat_arr, dh + 0x1C0, 8);
                if (is_ptr(mat_arr)) {
                    uint8_t mats[0x100];
                    if (!rd(mat_arr, mats, sizeof mats)) {
                        // Count material entries (each 0x20 bytes)
                        int mat_count = 0;
                        for (int m = 0; m < 8; m++) {
                            uint64_t mp;
                            memcpy(&mp, mats + m * 0x20, 8);
                            if (!is_ptr(mp)) break;
                            mat_count++;

                            // Read material for shader hash
                            uint8_t md[32];
                            if (!rd(mp, md, 32)) {
                                uint32_t hash;
                                memcpy(&hash, md + 8, 4);
                                LOG("    Material %d: hash=0x%08x", m, hash);
                            }
                        }
                        LOG("    Material count: %d", mat_count);
                    }
                }
            }
        }

        // Check the entity's parent/owner for ped reference
        if (is_ptr(entity)) {
            // In RAGE, entities often have a pointer to their parent at a known offset
            uint64_t parent = rq(entity + 0x30);
            if (is_ptr(parent)) {
                uint64_t pvt = rq(parent);
                LOG("\n  Entity parent at +0x30: 0x%llx (vt RVA: 0x%llx)",
                    (unsigned long long)parent,
                    is_ptr(pvt) ? (unsigned long long)(pvt - g_base) : 0ull);
            }
        }
    }

    // Also compare with a non-hair data!=0 block for reference
    LOG("\n\n========== REFERENCE: Block 0 (data!=0, NOT hair) ==========");
    {
        uint64_t blk = ped;
        uint64_t entity = rq(blk + 0x10);
        if (is_ptr(entity)) {
            uint8_t ent_buf[128];
            if (!rd(entity, ent_buf, 128)) {
                uint64_t evtab;
                memcpy(&evtab, ent_buf, 8);
                LOG("Block 0 entity @ 0x%llx (vt RVA: 0x%llx)",
                    (unsigned long long)entity,
                    is_ptr(evtab) ? (unsigned long long)(evtab - g_base) : 0ull);
                // Show same offsets for comparison
                for (int off = 0x40; off < 0x78; off += 4) {
                    uint32_t v;
                    memcpy(&v, ent_buf + off, 4);
                    if (v > 0 && v < 1000)
                        LOG("  entity+0x%02x: %u", off, v);
                }
            }
        }
    }

    notify("Hair Entity: done!");
    LOG("\n=== DONE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
