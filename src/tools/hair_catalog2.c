// hair_catalog2.c — Comprehensive ped component scanner + rodata catalog probe
// Scans ALL component blocks (up to 64) and dumps context around eboot hits.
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
#define LOG_FILE     "/data/hair_catalog2.log"
#define ACTIVE_VT_RVA 0xa15c0b0u
#define INACTIVE_VT_RVA 0xa2cef70u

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

static void dump_hex_at(uint64_t addr, int size, const char *label) {
    uint8_t *buf = malloc(size);
    if (!buf) return;
    if (rd(addr, buf, size)) { LOG("  FAILED read at 0x%llx for %s", (unsigned long long)addr, label); free(buf); return; }
    LOG("\n%s @ 0x%llx (%d bytes):", label, (unsigned long long)addr, size);
    for (int i = 0; i < size; i += 16) {
        char line[256]; int pos = snprintf(line, sizeof line, "  %llx:", (unsigned long long)(addr + i));
        for (int j = 0; j < 16 && i+j < size; j++)
            pos += snprintf(line+pos, sizeof(line)-pos, " %02x", buf[i+j]);
        // ASCII
        pos += snprintf(line+pos, sizeof(line)-pos, "  |");
        for (int j = 0; j < 16 && i+j < size; j++) {
            uint8_t c = buf[i+j];
            pos += snprintf(line+pos, sizeof(line)-pos, "%c", (c >= 0x20 && c < 0x7f) ? c : '.');
        }
        pos += snprintf(line+pos, sizeof(line)-pos, "|");
        LOG("%s", line);
    }
    free(buf);
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_catalog2 starting");
    notify("Hair Catalog 2: scanning...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // === PART 1: Scan ALL component blocks (up to 64) ===
    LOG("\n========== ALL PED COMPONENT BLOCKS (up to 64 slots) ==========");
    LOG("Slot | Status     | CompID | Data           | StyleHash | Entity VT RVA");
    LOG("-----|------------|--------|----------------|-----------|-------------");

    int hair_blocks[16];
    int n_hair = 0;

    for (int b = 0; b < 64; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt)) {
            // Check if it's all zeros (end of blocks)
            uint64_t v2 = rq(blk + 8);
            if (!is_ptr(vt) && vt == 0 && v2 == 0) {
                LOG("  %2d | END (zeros)", b);
                break;
            }
            LOG("  %2d | INVALID vt=0x%llx", b, (unsigned long long)vt);
            continue;
        }

        uint64_t vt_rva = vt - g_base;
        int active = (vt_rva == ACTIVE_VT_RVA);
        int inactive = (vt_rva == INACTIVE_VT_RVA);

        // Read key fields from the block
        uint8_t blk_data[0x100];
        if (rd(blk, blk_data, 0x100)) continue;

        uint8_t comp_id = blk_data[0x9C];
        uint64_t data_obj;
        memcpy(&data_obj, blk_data + 0xD8, 8);
        uint32_t style_hash;
        memcpy(&style_hash, blk_data + 0xF8, 4);

        uint64_t entity;
        memcpy(&entity, blk_data + 0x10, 8);
        uint64_t entity_vt = is_ptr(entity) ? rq(entity) : 0;
        uint64_t entity_vt_rva = is_ptr(entity_vt) ? entity_vt - g_base : 0;

        const char *status = active ? "ACTIVE" : (inactive ? "inactive" : "unknown");
        const char *hair_marker = "";
        if (active && data_obj == 0) {
            hair_marker = " *** HAIR ***";
            if (n_hair < 16) hair_blocks[n_hair++] = b;
        }

        LOG("  %2d | %-10s | 0x%02x   | 0x%014llx | 0x%04x    | 0x%llx%s",
            b, status, comp_id, (unsigned long long)data_obj, style_hash,
            (unsigned long long)entity_vt_rva, hair_marker);

        // For hair blocks, also show entity type and drawable info
        if (active && data_obj == 0 && is_ptr(entity)) {
            uint64_t drw;
            memcpy(&drw, blk_data + 0x20, 8);
            if (is_ptr(drw)) {
                uint8_t dh[16];
                rd(drw + 0xC8, dh, 1);
                uint8_t lod0_cnt = dh[0];
                // Read first material hash
                uint64_t mat_arr = rq(drw + 0x1C0);
                uint32_t first_mat_hash = 0;
                if (is_ptr(mat_arr)) {
                    uint64_t mp = rq(mat_arr);
                    if (is_ptr(mp)) {
                        rd(mp + 8, &first_mat_hash, 4);
                    }
                }
                LOG("       drawable=0x%llx lod0_cnt=%d first_mat=0x%08x",
                    (unsigned long long)drw, lod0_cnt, first_mat_hash);
            }

            // Check the byte at +0x9E and +0x9F for drawable/texture IDs
            LOG("       comp_meta bytes: +9C=%02x +9D=%02x +9E=%02x +9F=%02x",
                blk_data[0x9C], blk_data[0x9D], blk_data[0x9E], blk_data[0x9F]);

            // Also check +0x88 area (sometimes has style/variation info)
            uint32_t v88, v8c;
            memcpy(&v88, blk_data + 0x88, 4);
            memcpy(&v8c, blk_data + 0x8C, 4);
            LOG("       +0x88: 0x%08x  +0x8C: 0x%08x", v88, v8c);
        }
    }
    LOG("\nTotal hair blocks found: %d", n_hair);

    // === PART 2: Probe eboot rodata hits ===
    LOG("\n\n========== EBOOT RODATA CONTEXT AROUND STYLE HASH HITS ==========");

    // Hit 1: 0xBCE2 at RVA 0xE1DE02C
    dump_hex_at(g_base + 0xE1DE000, 256, "Context around 0xBCE2 hit (RVA 0xE1DE02C)");

    // Hit 2: 0x0F3A at RVA 0xE55B024
    dump_hex_at(g_base + 0xE55B000, 256, "Context around 0x0F3A hit (RVA 0xE55B024)");

    // Hit 3: 0x0F3A at RVA 0xE1C8840 (near ped ptr)
    dump_hex_at(g_base + 0xE1C8800, 256, "Context around 0x0F3A hit (RVA 0xE1C8840)");

    // Hit 4: 0x2247 at RVA 0xE1DB910 (near ped ptr)
    dump_hex_at(g_base + 0xE1DB900, 256, "Context around 0x2247 hit (RVA 0xE1DB910)");

    // === PART 3: Look at the ped's drawable data pointer ===
    LOG("\n\n========== PED DRAWABLE/APPEARANCE DATA ==========");

    // Check ped+0x228 (had vt RVA 0xa34d1f0 — might be appearance data)
    uint64_t pd_ptr = rq(ped + 0x228);
    if (is_ptr(pd_ptr)) {
        dump_hex_at(pd_ptr, 512, "ped+0x228 (vt RVA 0xa34d1f0 — possible appearance/variation data)");

        // Follow its pointers
        for (int off = 0; off < 128; off += 8) {
            uint64_t sub = rq(pd_ptr + off);
            if (is_ptr(sub) && sub != pd_ptr) {
                char lbl[64];
                uint64_t svt = rq(sub);
                snprintf(lbl, sizeof lbl, "  pd228->+%02x (vt RVA 0x%llx)",
                    off, is_ptr(svt) ? (unsigned long long)(svt - g_base) : 0ull);
                dump_hex_at(sub, 256, lbl);
            }
        }
    }

    // Check ped+0x210 (had entity-like structure)
    uint64_t p210 = rq(ped + 0x210);
    if (is_ptr(p210)) {
        uint64_t p210_vt = rq(p210);
        LOG("\nped+0x210 -> 0x%llx (vt RVA 0x%llx)",
            (unsigned long long)p210,
            is_ptr(p210_vt) ? (unsigned long long)(p210_vt - g_base) : 0ull);
    }

    // === PART 4: Search for a table of drawable hashes ===
    // Look for arrays where multiple style hashes appear with consistent stride
    LOG("\n\n========== SEARCHING FOR STYLE HASH TABLE ==========");

    // Collect all style hashes from active blocks
    uint32_t all_hashes[64];
    int n_hashes = 0;
    for (int b = 0; b < 64; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint32_t h;
        rd(blk + 0xF8, &h, 4);
        if (h != 0 && n_hashes < 64) {
            // Check if we already have this hash
            int dup = 0;
            for (int i = 0; i < n_hashes; i++) if (all_hashes[i] == h) { dup = 1; break; }
            if (!dup) all_hashes[n_hashes++] = h;
        }
    }
    LOG("Unique style hashes from active blocks: %d", n_hashes);
    for (int i = 0; i < n_hashes; i++)
        LOG("  hash[%d] = 0x%04x", i, all_hashes[i]);

    // Now search near each hash in the eboot data for a table pattern
    // Check if any of these hashes appear together in a contiguous region
    if (n_hashes >= 2) {
        LOG("\nSearching eboot data for regions containing multiple hashes...");
        #define SCAN_CHUNK 0x10000
        uint8_t *chunk = malloc(SCAN_CHUNK);
        if (chunk) {
            // Scan the data section more broadly
            for (uint64_t addr = g_base + 0xD000000; addr < g_base + 0x10000000; addr += SCAN_CHUNK) {
                if (rd(addr, chunk, SCAN_CHUNK)) continue;
                // Count how many unique hashes appear in this chunk
                int found_mask = 0;
                for (size_t off = 0; off + 4 <= SCAN_CHUNK; off += 4) {
                    uint32_t v;
                    memcpy(&v, chunk + off, 4);
                    for (int h = 0; h < n_hashes && h < 16; h++) {
                        if (v == all_hashes[h]) found_mask |= (1 << h);
                    }
                }
                int count = __builtin_popcount(found_mask);
                if (count >= 2) {
                    LOG("  MULTI-HASH region at RVA 0x%llx: %d unique hashes (mask=0x%x)",
                        (unsigned long long)(addr - g_base), count, found_mask);
                    // Dump the specific offsets where hashes were found
                    for (size_t off = 0; off + 4 <= SCAN_CHUNK; off += 4) {
                        uint32_t v;
                        memcpy(&v, chunk + off, 4);
                        for (int h = 0; h < n_hashes; h++) {
                            if (v == all_hashes[h]) {
                                LOG("    hash 0x%04x at RVA 0x%llx (chunk+0x%zx)",
                                    v, (unsigned long long)(addr + off - g_base), off);
                            }
                        }
                    }
                }
            }
            free(chunk);
        }
        #undef SCAN_CHUNK
    }

    // === PART 5: Check the component ID byte meaning ===
    // Dump a summary of all component IDs to understand the mapping
    LOG("\n\n========== COMPONENT ID SUMMARY ==========");
    for (int b = 0; b < 64; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt)) {
            uint64_t v2 = rq(blk + 8);
            if (vt == 0 && v2 == 0) break;
            continue;
        }
        if ((vt - g_base) != ACTIVE_VT_RVA) continue;

        uint8_t meta[8];
        rd(blk + 0x98, meta, 8);
        uint64_t data_obj = rq(blk + 0xD8);
        uint32_t style_hash;
        rd(blk + 0xF8, &style_hash, 4);

        LOG("  slot %2d: comp_id=%02x flags=%02x%02x%02x | data=%s | hash=0x%04x | meta98=%02x%02x%02x%02x%02x%02x%02x%02x",
            b, meta[4], meta[5], meta[6], meta[7],
            data_obj == 0 ? "NULL" : "set ",
            style_hash,
            meta[0], meta[1], meta[2], meta[3], meta[4], meta[5], meta[6], meta[7]);
    }

    notify("Hair Catalog 2: done!");
    LOG("\n=== DONE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
