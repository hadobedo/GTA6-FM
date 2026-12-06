// hair_catalog.c — Search game memory for hairstyle catalog table
// by scanning for known style hash values (0x2247, 0xBCE2, 0x0F3A)
// clustered together in memory.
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
#define LOG_FILE     "/data/hair_catalog.log"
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

// Known style hashes from our two hairstyle observations
static const uint32_t KNOWN_HASHES[] = {
    0x2247, 0xBCE2, 0x0F3A
};
#define N_KNOWN (sizeof(KNOWN_HASHES)/sizeof(KNOWN_HASHES[0]))

// Scan a memory region for 32-bit values matching known hashes
static void scan_region(uint64_t start, uint64_t end, const char *region_name) {
    #define CHUNK 0x10000
    uint8_t *buf = malloc(CHUNK);
    if (!buf) return;

    int found = 0;
    for (uint64_t addr = start; addr < end && found < 200; addr += CHUNK) {
        size_t len = CHUNK;
        if (addr + len > end) len = (size_t)(end - addr);
        if (rd(addr, buf, len)) continue;

        for (size_t off = 0; off + 4 <= len; off += 4) {
            uint32_t val;
            memcpy(&val, buf + off, 4);
            for (int h = 0; h < (int)N_KNOWN; h++) {
                if (val == KNOWN_HASHES[h]) {
                    uint64_t hit_addr = addr + off;
                    LOG("  MATCH 0x%04x at 0x%llx (%s+0x%llx)",
                        KNOWN_HASHES[h], (unsigned long long)hit_addr,
                        region_name, (unsigned long long)(hit_addr - start));

                    // Dump context around the hit (64 bytes before, 64 after)
                    uint8_t ctx[192];
                    uint64_t ctx_start = hit_addr >= 64 ? hit_addr - 64 : start;
                    if (!rd(ctx_start, ctx, 192)) {
                        int ctx_off = (int)(hit_addr - ctx_start);
                        // Check if other known hashes are nearby
                        int nearby = 0;
                        for (size_t c = 0; c + 4 <= 192; c += 4) {
                            uint32_t cv;
                            memcpy(&cv, ctx + c, 4);
                            for (int h2 = 0; h2 < (int)N_KNOWN; h2++) {
                                if (cv == KNOWN_HASHES[h2] && (int)c != ctx_off)
                                    nearby++;
                            }
                        }
                        if (nearby > 0) {
                            LOG("    *** %d other known hashes within 192 bytes! POSSIBLE CATALOG ***", nearby);
                            // Dump the full context
                            for (size_t i = 0; i < 192; i += 16) {
                                char line[256]; int pos = snprintf(line, sizeof line,
                                    "    %llx:", (unsigned long long)(ctx_start + i));
                                for (size_t j = 0; j < 16 && i+j < 192; j++)
                                    pos += snprintf(line+pos, sizeof(line)-pos, " %02x", ctx[i+j]);
                                LOG("%s", line);
                            }
                        }
                    }
                    found++;
                    if (found >= 200) break;
                }
            }
        }
    }
    free(buf);
    if (found == 0) LOG("  (no matches in %s)", region_name);
    else LOG("  Total matches in %s: %d", region_name, found);
    #undef CHUNK
}

// Also look at the current hair blocks' blk+0xF8 value and search
// for structures that reference it
static void scan_for_style_refs(uint64_t ped) {
    LOG("\n=== CURRENT HAIR BLOCK STYLE IDS ===");
    uint32_t current_ids[16];
    int n_hair = 0;
    for (int b = 0; b < 16; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint64_t data = rq(blk + 0xD8);
        if (data != 0) continue;

        uint32_t style_id;
        rd(blk + 0xF8, &style_id, 4);
        LOG("  Block %d: style_id=0x%04x", b, style_id);
        current_ids[n_hair++] = style_id;

        // Also read +0x90-0x9F for component type info
        uint8_t comp_info[16];
        rd(blk + 0x90, comp_info, 16);
        LOG("    +0x90: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
            comp_info[0], comp_info[1], comp_info[2], comp_info[3],
            comp_info[4], comp_info[5], comp_info[6], comp_info[7],
            comp_info[8], comp_info[9], comp_info[10], comp_info[11],
            comp_info[12], comp_info[13], comp_info[14], comp_info[15]);
    }
    LOG("  Found %d hair blocks", n_hair);
}

// Scan ped's component variation data — RAGE stores appearance data
// as (component_id, drawable_id, texture_id) tuples
static void scan_ped_appearance(uint64_t ped) {
    LOG("\n=== PED APPEARANCE / COMPONENT VARIATION DATA ===");

    // In GTA V/VI, ped appearance data is typically at specific offsets
    // from the ped base. Try common RAGE offsets for CPedDrawableData.
    // The ped's drawable data pointer is often at ped+0x110 or similar.

    // Search a wider area for the drawable data structure
    for (int off = 0x100; off < 0x300; off += 8) {
        uint64_t p = rq(ped + off);
        if (!is_ptr(p)) continue;
        uint64_t pvt = rq(p);
        if (!is_ptr(pvt)) continue;

        // Check if this looks like a drawable data array
        // (should contain small integers for component/drawable/texture IDs)
        uint8_t test[128];
        if (rd(p, test, 128)) continue;

        // Count how many small values (< 256) appear in the first 64 bytes after vtable
        int small_count = 0;
        for (int i = 8; i < 64; i += 4) {
            uint32_t v;
            memcpy(&v, test + i, 4);
            if (v < 256) small_count++;
        }

        if (small_count > 5) {
            LOG("  ped+0x%x -> 0x%llx (vt RVA=0x%llx) has %d small values — possible appearance data",
                off, (unsigned long long)p, (unsigned long long)(pvt - g_base), small_count);
            // Dump first 128 bytes
            for (size_t i = 0; i < 128; i += 16) {
                char line[256]; int pos = snprintf(line, sizeof line, "    +%04zx:", i);
                for (size_t j = 0; j < 16 && i+j < 128; j++)
                    pos += snprintf(line+pos, sizeof(line)-pos, " %02x", test[i+j]);
                LOG("%s", line);
            }
        }
    }

    // Also check the area right after the ped component blocks (ped + 0x1000)
    // This is where RAGE often stores additional ped metadata
    LOG("\n  Ped metadata after component blocks (ped+0x1000 to ped+0x1200):");
    uint8_t meta[0x200];
    if (!rd(ped + 0x1000, meta, sizeof meta)) {
        for (size_t i = 0; i < 0x200; i += 16) {
            // Only print lines with non-zero content
            int has_data = 0;
            for (size_t j = 0; j < 16; j++) if (meta[i+j]) has_data = 1;
            if (has_data) {
                char line[256]; int pos = snprintf(line, sizeof line, "    +%04zx:", 0x1000 + i);
                for (size_t j = 0; j < 16; j++)
                    pos += snprintf(line+pos, sizeof(line)-pos, " %02x", meta[i+j]);
                LOG("%s", line);
            }
        }
    }

    // Try further out — ped+0x1800 to ped+0x2000 often has variation/outfit data
    LOG("\n  Ped variation area (ped+0x1800 to ped+0x2000):");
    uint8_t var[0x800];
    if (!rd(ped + 0x1800, var, sizeof var)) {
        for (size_t i = 0; i < 0x800; i += 16) {
            int has_data = 0;
            for (size_t j = 0; j < 16; j++) if (var[i+j]) has_data = 1;
            if (has_data) {
                char line[256]; int pos = snprintf(line, sizeof line, "    +%04zx:", 0x1800 + i);
                for (size_t j = 0; j < 16; j++)
                    pos += snprintf(line+pos, sizeof(line)-pos, " %02x", var[i+j]);
                LOG("%s", line);
            }
        }
    }
}

// Search for the style hash in the game's data segments
static void scan_game_data(void) {
    LOG("\n=== SCANNING GAME DATA SEGMENTS FOR STYLE HASHES ===");

    // The eboot .rdata/.data sections typically start around BASE+0x8000000
    // and extend for several hundred MB. We'll scan key ranges.

    // First scan near the eboot base (static data)
    // Try the data section: typically starts after code
    // For GTA VI the eboot is huge — scan in targeted ranges

    // Range 1: eboot static data (.rodata/.data)
    // These are typically at high RVAs in the eboot
    LOG("\nScanning eboot .rodata area (BASE+0xE000000 to BASE+0xF000000)...");
    scan_region(g_base + 0xE000000, g_base + 0xF000000, "eboot_rodata");

    LOG("\nScanning eboot .data area (BASE+0xF000000 to BASE+0x10000000)...");
    scan_region(g_base + 0xF000000, g_base + 0x10000000, "eboot_data");

    // Range 2: near the ped pointer (RVA 0xDCDBCB0 is in .bss/.data)
    LOG("\nScanning near ped pointer area (RVA 0xDC00000 to 0xDE00000)...");
    scan_region(g_base + 0xDC00000, g_base + 0xDE00000, "near_ped_ptr");
}

// Search heap near known game objects for style catalog
static void scan_heap_near_objects(uint64_t ped) {
    LOG("\n=== SCANNING HEAP NEAR GAME OBJECTS ===");

    // Scan around the ped object itself (±1MB)
    uint64_t ped_region_start = ped > 0x100000 ? ped - 0x100000 : ped;
    uint64_t ped_region_end = ped + 0x100000;
    LOG("\nScanning near ped (0x%llx ± 1MB)...",
        (unsigned long long)ped);
    scan_region(ped_region_start, ped_region_end, "near_ped");

    // Scan around the drawable pointer
    for (int b = 0; b < 16; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint64_t data = rq(blk + 0xD8);
        if (data != 0) continue;

        uint64_t entity = rq(blk + 0x10);
        if (!is_ptr(entity)) continue;

        // Follow entity pointers to find related data structures
        // The entity's parent at +0x30 might lead to the shop/barber system
        uint64_t parent = rq(entity + 0x30);
        if (is_ptr(parent)) {
            LOG("\nEntity parent at 0x%llx, scanning ±256KB...",
                (unsigned long long)parent);
            uint64_t ps = parent > 0x40000 ? parent - 0x40000 : parent;
            scan_region(ps, parent + 0x40000, "entity_parent");
        }
        break; // only need one hair block's entity
    }
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_catalog starting");
    notify("Hair Catalog: scanning...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // Step 1: Show current hair style IDs
    scan_for_style_refs(ped);

    // Step 2: Look at ped appearance data structures
    scan_ped_appearance(ped);

    // Step 3: Scan game data segments
    scan_game_data();

    // Step 4: Scan heap near known objects
    scan_heap_near_objects(ped);

    notify("Hair Catalog: done!");
    LOG("\n=== DONE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
