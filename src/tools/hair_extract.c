// hair_extract.c — Dump the hair drawable structure to understand its format
// and locate vertex/index buffers for mesh extraction.
// Walks the drawable (vtable RVA 0xa3b8628) pointer tree,
// dumping all sub-structures it finds.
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
#define LOG_FILE     "/data/hair_extract.log"
#define DUMP_DIR     "/data/hair_dump"
#define NUM_BLOCKS   12

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);
int sceKernelMkdir(const char *, int);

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

static void dump_hex_log(const char *label, uint64_t addr, const uint8_t *data, int len) {
    LOG("--- %s @ 0x%llx (%d bytes) ---", label, (unsigned long long)addr, len);
    for (int i = 0; i < len; i += 32) {
        char line[256], *p = line;
        p += sprintf(p, "  +%04x: ", i);
        for (int j = 0; j < 32 && i + j < len; j++)
            p += sprintf(p, "%02x ", data[i + j]);
        LOG("%s", line);
    }
}

static int dump_to_file(const char *name, uint64_t addr, int size) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", DUMP_DIR, name);
    uint8_t *buf = malloc((size_t)size);
    if (!buf) return -1;
    if (rd(addr, buf, (size_t)size)) { free(buf); return -1; }
    FILE *f = fopen(path, "wb");
    if (!f) { free(buf); return -1; }
    fwrite(buf, 1, (size_t)size, f);
    fclose(f);
    free(buf);
    LOG("  dumped %d bytes to %s", size, path);
    return 0;
}

// Walk a pointer tree, dumping each level
static void walk_ptrs(const char *prefix, uint64_t addr, int size, int depth) {
    if (depth > 4 || !addr || !is_ptr(addr)) return;

    uint8_t *buf = malloc((size_t)size);
    if (!buf) return;
    if (rd(addr, buf, (size_t)size)) { free(buf); return; }

    dump_hex_log(prefix, addr, buf, size > 512 ? 512 : size);

    // dump full region to file
    char fname[128];
    snprintf(fname, sizeof fname, "%s_0x%llx.bin", prefix, (unsigned long long)addr);
    char fpath[256];
    snprintf(fpath, sizeof fpath, "%s/%s", DUMP_DIR, fname);
    FILE *f = fopen(fpath, "wb");
    if (f) { fwrite(buf, 1, (size_t)size, f); fclose(f); }

    // scan for pointers and recurse on interesting ones
    if (depth < 3) {
        int ptr_count = 0;
        for (int off = 0; off + 8 <= size && ptr_count < 20; off += 8) {
            uint64_t v;
            memcpy(&v, buf + off, 8);
            if (is_ptr(v)) {
                // read target vtable to classify
                uint64_t tvt = rq(v);
                char sub_prefix[128];
                snprintf(sub_prefix, sizeof sub_prefix, "%s_%04x", prefix, off);
                LOG("  %s+%04x -> 0x%llx (target vt RVA: %#llx)",
                    prefix, off, (unsigned long long)v,
                    is_ptr(tvt) ? (unsigned long long)(tvt - g_base) : 0ull);
                ptr_count++;
            }
        }
    }

    free(buf);
}

// Scan for vertex buffer signatures: arrays of floats in reasonable range
static void scan_for_vertices(uint64_t addr, int size) {
    uint8_t *buf = malloc((size_t)size);
    if (!buf) return;
    if (rd(addr, buf, (size_t)size)) { free(buf); return; }

    // look for runs of float triplets (x,y,z) in -100..100 range
    int best_start = -1, best_count = 0;
    int cur_start = -1, cur_count = 0;

    for (int off = 0; off + 12 <= size; off += 4) {
        float fx, fy, fz;
        memcpy(&fx, buf + off, 4);
        memcpy(&fy, buf + off + 4, 4);
        memcpy(&fz, buf + off + 8, 4);

        int valid = (fx > -100.0f && fx < 100.0f &&
                     fy > -100.0f && fy < 100.0f &&
                     fz > -100.0f && fz < 100.0f &&
                     (fx != 0.0f || fy != 0.0f || fz != 0.0f));

        if (valid) {
            if (cur_start < 0) cur_start = off;
            cur_count++;
        } else {
            if (cur_count > best_count) {
                best_start = cur_start;
                best_count = cur_count;
            }
            cur_start = -1;
            cur_count = 0;
        }
    }
    if (cur_count > best_count) { best_start = cur_start; best_count = cur_count; }

    if (best_count >= 10) {
        LOG("  VERTEX CANDIDATE: offset %#x, %d consecutive float triples", best_start, best_count);
        float fx, fy, fz;
        for (int i = 0; i < 5 && best_start + i * 12 + 12 <= size; i++) {
            memcpy(&fx, buf + best_start + i * 12, 4);
            memcpy(&fy, buf + best_start + i * 12 + 4, 4);
            memcpy(&fz, buf + best_start + i * 12 + 8, 4);
            LOG("    v[%d]: %.4f %.4f %.4f", i, fx, fy, fz);
        }
    }

    free(buf);
}

// Deep walk a drawable structure following GTA's typical layout:
// drawable -> shader group -> geometries -> vertex/index buffers
static void walk_drawable(uint64_t drw_addr) {
    LOG("\n========================================");
    LOG("WALKING DRAWABLE @ 0x%llx", (unsigned long long)drw_addr);
    LOG("========================================");

    // dump the drawable header (typically ~0x200 bytes in RAGE engine)
    uint8_t drw[0x400];
    if (rd(drw_addr, drw, sizeof drw)) { LOG("can't read drawable"); return; }
    dump_hex_log("drawable", drw_addr, drw, 0x200);
    dump_to_file("drawable.bin", drw_addr, 0x400);

    // vtable
    uint64_t vt;
    memcpy(&vt, drw, 8);
    LOG("\nvtable: 0x%llx (RVA: %#llx)", (unsigned long long)vt,
        is_ptr(vt) ? (unsigned long long)(vt - g_base) : 0ull);

    // scan all pointers in the drawable header
    LOG("\n=== DRAWABLE POINTER MAP ===");
    for (int off = 0; off < 0x200; off += 8) {
        uint64_t v;
        memcpy(&v, drw + off, 8);
        if (is_ptr(v)) {
            uint64_t tvt = rq(v);
            LOG("  drw+%04x -> 0x%llx (target vt RVA: %#llx)",
                off, (unsigned long long)v,
                is_ptr(tvt) ? (unsigned long long)(tvt - g_base) : 0ull);
        }
    }

    // Follow key offsets common in RAGE drawables:
    // +0x08: usually a pgBase/resource pointer
    // +0x10: shader group
    // +0x18: skeleton
    // +0x20: bounding sphere/box
    // +0x28/+0x30: LOD group pointers
    // +0x48: geometry collection (pgArray<grmGeometry*>)

    // Try to find geometry by walking each pointer and looking for
    // sub-structures with vertex buffer references
    LOG("\n=== FOLLOWING KEY POINTERS ===");

    for (int off = 0x08; off < 0x100; off += 8) {
        uint64_t v;
        memcpy(&v, drw + off, 8);
        if (!is_ptr(v)) continue;

        uint8_t sub[0x200];
        if (rd(v, sub, sizeof sub)) continue;

        uint64_t sub_vt;
        memcpy(&sub_vt, sub, 8);

        char label[64];
        snprintf(label, sizeof label, "drw_%04x", off);
        LOG("\n--- drw+%04x -> 0x%llx (vt RVA: %#llx) ---",
            off, (unsigned long long)v,
            is_ptr(sub_vt) ? (unsigned long long)(sub_vt - g_base) : 0ull);
        dump_hex_log(label, v, sub, 0x100);

        // dump to file
        char fname[64];
        snprintf(fname, sizeof fname, "drw_%04x.bin", off);
        dump_to_file(fname, v, 0x200);

        // second level: follow pointers from this sub-structure
        for (int soff = 0x08; soff < 0x100; soff += 8) {
            uint64_t sv;
            memcpy(&sv, sub + soff, 8);
            if (!is_ptr(sv)) continue;

            uint8_t sub2[0x200];
            if (rd(sv, sub2, sizeof sub2)) continue;

            uint64_t sv_vt;
            memcpy(&sv_vt, sub2, 8);

            char label2[64];
            snprintf(label2, sizeof label2, "drw_%04x_%04x", off, soff);
            LOG("  sub+%04x -> 0x%llx (vt RVA: %#llx)",
                soff, (unsigned long long)sv,
                is_ptr(sv_vt) ? (unsigned long long)(sv_vt - g_base) : 0ull);

            // check if this looks like a vertex buffer (large allocation with float data)
            scan_for_vertices(sv, 0x1000);

            // dump to file
            char fname2[64];
            snprintf(fname2, sizeof fname2, "drw_%04x_%04x.bin", off, soff);
            dump_to_file(fname2, sv, 0x1000);

            // third level for geometry arrays
            for (int ssoff = 0x08; ssoff < 0x80; ssoff += 8) {
                uint64_t ssv;
                memcpy(&ssv, sub2 + ssoff, 8);
                if (!is_ptr(ssv)) continue;

                char label3[64];
                snprintf(label3, sizeof label3, "drw_%04x_%04x_%04x", off, soff, ssoff);
                scan_for_vertices(ssv, 0x2000);

                char fname3[80];
                snprintf(fname3, sizeof fname3, "drw_%04x_%04x_%04x.bin", off, soff, ssoff);
                dump_to_file(fname3, ssv, 0x2000);
            }
        }
    }

    LOG("\n=== DRAWABLE WALK COMPLETE ===");
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    sceKernelMkdir(DUMP_DIR, 0777);
    LOG("hair_extract starting");
    notify("Hair Extract: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); notify("Hair Extract: no game!"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); notify("Hair Extract: no ped!"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // Find the hair block: scan all blocks for active ones (vtable 0xa55c0b0)
    // and identify hair by block position (Block 3 is typically hair in the
    // initial layout, but we also check the probe data)
    LOG("\n=== SCANNING ALL PED BLOCKS ===");
    uint64_t hair_drawable = 0;
    int hair_block = -1;

    for (int b = 0; b < NUM_BLOCKS; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        uint64_t drw = rq(blk + 0x20);
        uint64_t ent = rq(blk + 0x10);
        uint64_t data = rq(blk + 0xD8);

        int active = is_ptr(vt) && ((vt - g_base) == 0xa15c0b0ull);
        LOG("Block %2d: vt_rva=%#llx %s drw=%llx ent=%llx data=%llx",
            b, is_ptr(vt) ? (unsigned long long)(vt - g_base) : 0ull,
            active ? "ACTIVE" : "inactive",
            (unsigned long long)drw,
            (unsigned long long)ent,
            (unsigned long long)data);

        if (active && is_ptr(drw)) {
            uint64_t drw_vt = rq(drw);
            uint64_t drw_vt_rva = is_ptr(drw_vt) ? drw_vt - g_base : 0;
            LOG("  drawable vt RVA: %#llx", (unsigned long long)drw_vt_rva);

            // dump all active drawables, but mark block 3 as primary hair candidate
            if (b == 3 || (b >= 3 && hair_block < 0)) {
                hair_drawable = drw;
                hair_block = b;
            }
        }
    }

    if (!hair_drawable) {
        LOG("no hair drawable found");
        notify("Hair Extract: no drawable!");
        goto done;
    }

    LOG("\nUsing Block %d drawable @ 0x%llx as hair", hair_block, (unsigned long long)hair_drawable);
    notify("Hair Extract: dumping block %d...", hair_block);

    // Walk the drawable structure
    walk_drawable(hair_drawable);

    // Also dump a couple more drawables for comparison
    for (int b = 0; b < NUM_BLOCKS; b++) {
        if (b == hair_block) continue;
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        uint64_t drw = rq(blk + 0x20);
        int active = is_ptr(vt) && ((vt - g_base) == 0xa15c0b0ull);
        if (active && is_ptr(drw) && b == 0) {
            LOG("\n\n=== BLOCK 0 (body) DRAWABLE FOR COMPARISON ===");
            // just dump the header for format comparison
            uint8_t hdr[0x200];
            if (!rd(drw, hdr, sizeof hdr))
                dump_hex_log("body_drawable", drw, hdr, 0x200);
            break;
        }
    }

    notify("Hair Extract: done! Check /data/hair_dump/");

done:
    if (g_log) fclose(g_log);
    return 0;
}
