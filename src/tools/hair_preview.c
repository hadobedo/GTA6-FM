// hair_preview.c — Hunt for the barber's preview ped.
// Run WHILE at the barber to find the separate model used for previews.
// Strategy:
//   1. Scan heap near player ped for active component blocks with comp_id=0x02
//   2. Check eboot globals near RVA_PED for other ped/world pointers
//   3. Monitor any non-player hair blocks for style changes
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
#define LOG_FILE     "/data/hair_preview.log"
#define ACTIVE_VT    0xa55c0b0ull   // BASE + 0xa15c0b0
#define HAIR_COMP_ID 0x02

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

// Store found hair block addresses
#define MAX_HITS 512
static uint64_t hair_hits[MAX_HITS];
static uint32_t hair_hashes[MAX_HITS];
static int n_hits = 0;

static void add_hit(uint64_t addr, uint32_t hash) {
    if (n_hits < MAX_HITS) {
        hair_hits[n_hits] = addr;
        hair_hashes[n_hits] = hash;
        n_hits++;
    }
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_preview: hunting for barber preview ped");
    notify("Preview Hunter: scanning...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("player ped component base @ 0x%llx", (unsigned long long)ped);

    // Player hair slot address
    uint64_t player_hair = ped + 0x100; // slot 1
    LOG("player hair slot @ 0x%llx\n", (unsigned long long)player_hair);

    // ================================================================
    // PART 1: Scan eboot globals around RVA_PED for related pointers
    // ================================================================
    LOG("=== EBOOT GLOBALS NEAR RVA_PED (0x%x) ===", RVA_PED);

    // The ped pointer is in eboot .data. Scan ±0x2000 for pointers
    // that land in the same heap region (0x11xxxxxxxxx)
    uint64_t ped_region_lo = (ped & 0xFFF0000000ull);         // 0x1110000000
    uint64_t ped_region_hi = ped_region_lo + 0x100000000ull;   // +4GB
    LOG("player ped region: 0x%llx - 0x%llx",
        (unsigned long long)ped_region_lo, (unsigned long long)ped_region_hi);

    int global_ptrs = 0;
    for (int off = -0x2000; off <= 0x2000; off += 8) {
        uint64_t gaddr = g_base + RVA_PED + off;
        uint64_t gval = rq(gaddr);
        if (!is_ptr(gval)) continue;
        if (gval >= ped_region_lo && gval < ped_region_hi && gval != ped) {
            // This global points to the same heap region as the player ped
            // Check if it looks like a ped (has component blocks)
            uint64_t vt0 = rq(gval);
            int has_active = is_ptr(vt0) && vt0 == ACTIVE_VT;

            // Check slot 1 comp_id
            uint8_t cid = 0;
            rd(gval + 0x100 + 0x9C, &cid, 1);

            // Also check if the pointed-to object itself has a vtable
            uint64_t obj_vt = rq(gval);
            uint64_t obj_vt_rva = is_ptr(obj_vt) ? obj_vt - g_base : 0;

            LOG("  RVA 0x%x+%d → 0x%llx (vt RVA 0x%llx) slot0_active=%d slot1_cid=0x%02x",
                RVA_PED, off, (unsigned long long)gval,
                (unsigned long long)obj_vt_rva, has_active, cid);
            global_ptrs++;

            // If this looks like a ped (has active components), check hair
            if (has_active || cid == HAIR_COMP_ID) {
                uint32_t h;
                rd(gval + 0x100 + 0xF8, &h, 4);
                LOG("    *** POTENTIAL PED: slot 1 hash=0x%04x", h);
                add_hit(gval + 0x100, h);
            }

            // Follow one more level: this might be a pointer to a struct
            // containing a ped pointer
            for (int sub = 0; sub < 0x100; sub += 8) {
                uint64_t subp = rq(gval + sub);
                if (!is_ptr(subp) || subp < ped_region_lo || subp >= ped_region_hi) continue;
                uint64_t svt = rq(subp);
                if (svt == ACTIVE_VT) {
                    uint8_t scid;
                    rd(subp + 0x100 + 0x9C, &scid, 1);
                    if (scid == HAIR_COMP_ID) {
                        uint32_t sh;
                        rd(subp + 0x100 + 0xF8, &sh, 4);
                        LOG("    → sub+0x%x → 0x%llx: PED with hair hash=0x%04x",
                            sub, (unsigned long long)subp, sh);
                        add_hit(subp + 0x100, sh);
                    }
                }
            }

            if (global_ptrs > 50) break;
        }
    }
    LOG("Found %d global pointers to ped region\n", global_ptrs);

    // ================================================================
    // PART 2: Heap scan for active component blocks with comp_id=0x02
    // Scan ±128MB from player ped, check every 0x100-aligned address
    // ================================================================
    LOG("=== HEAP SCAN FOR HAIR COMPONENTS (±128MB) ===");

    uint64_t scan_lo = ped - 0x8000000ull;  // -128MB
    uint64_t scan_hi = ped + 0x8000000ull;  // +128MB
    // Align to 64KB
    scan_lo &= ~0xFFFFull;
    scan_hi = (scan_hi + 0xFFFF) & ~0xFFFFull;

    LOG("Scanning 0x%llx - 0x%llx (256 MB)...",
        (unsigned long long)scan_lo, (unsigned long long)scan_hi);

    int chunks_scanned = 0;
    int vtable_hits = 0;
    int hair_found = 0;
    uint8_t *chunk = malloc(0x10000); // 64KB
    if (!chunk) { LOG("malloc failed"); goto done; }

    for (uint64_t addr = scan_lo; addr < scan_hi; addr += 0x10000) {
        if (rd(addr, chunk, 0x10000)) {
            continue; // unreadable region, skip
        }
        chunks_scanned++;

        // Check every 0x100-aligned position for the vtable
        for (int off = 0; off < 0x10000; off += 0x100) {
            uint64_t vt;
            memcpy(&vt, chunk + off, 8);
            if (vt != ACTIVE_VT) continue;

            vtable_hits++;
            uint64_t blk_addr = addr + off;

            // Check comp_id at +0x9C
            uint8_t cid = chunk[off + 0x9C];
            if (cid != HAIR_COMP_ID) continue;

            // This is a hair component block!
            hair_found++;
            uint32_t hash;
            memcpy(&hash, chunk + off + 0xF8, 4);

            uint64_t drw, data_obj;
            memcpy(&drw, chunk + off + 0x20, 8);
            memcpy(&data_obj, chunk + off + 0xD8, 8);

            int is_player = (blk_addr == player_hair);
            LOG("  HAIR @ 0x%llx: hash=0x%04x drw=0x%llx data=%s %s",
                (unsigned long long)blk_addr, hash,
                (unsigned long long)drw,
                data_obj == 0 ? "NULL" : "set",
                is_player ? "[PLAYER]" : "*** NON-PLAYER ***");

            if (!is_player) {
                add_hit(blk_addr, hash);
                // Dump some context for non-player hair blocks
                LOG("    Block hex (first 64 bytes):");
                for (int r = 0; r < 64; r += 16) {
                    LOG("      +%02x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                        r,
                        chunk[off+r+0],  chunk[off+r+1],  chunk[off+r+2],  chunk[off+r+3],
                        chunk[off+r+4],  chunk[off+r+5],  chunk[off+r+6],  chunk[off+r+7],
                        chunk[off+r+8],  chunk[off+r+9],  chunk[off+r+10], chunk[off+r+11],
                        chunk[off+r+12], chunk[off+r+13], chunk[off+r+14], chunk[off+r+15]);
                }
            }
        }

        // Progress every 512 chunks (~32MB)
        if (chunks_scanned % 512 == 0) {
            LOG("  ... scanned %d MB, %d vtable hits, %d hair blocks",
                chunks_scanned / 16, vtable_hits, hair_found);
        }
    }

    LOG("\nHeap scan done: %d chunks, %d active vtable hits, %d hair blocks found",
        chunks_scanned, vtable_hits, hair_found);
    free(chunk);

    // ================================================================
    // PART 3: If non-player hair blocks found, monitor them for changes
    // ================================================================
    if (n_hits > 0) {
        LOG("\n=== MONITORING %d NON-PLAYER HAIR BLOCKS ===", n_hits);
        notify("Found %d non-player hair blocks!", n_hits);

        // Monitor for 30 seconds, check for hash changes
        for (int iter = 0; iter < 300; iter++) {
            for (int i = 0; i < n_hits; i++) {
                uint64_t blk = hair_hits[i];
                // Verify still active
                uint64_t vt = rq(blk);
                if (vt != ACTIVE_VT) {
                    if (hair_hashes[i] != 0xDEAD) {
                        LOG("  block 0x%llx deactivated", (unsigned long long)blk);
                        hair_hashes[i] = 0xDEAD;
                    }
                    continue;
                }
                uint32_t h;
                rd(blk + 0xF8, &h, 4);
                if (h != hair_hashes[i] && hair_hashes[i] != 0xDEAD) {
                    LOG("  *** HASH CHANGE @ 0x%llx: 0x%04x → 0x%04x (iter %d)",
                        (unsigned long long)blk, hair_hashes[i], h, iter);
                    hair_hashes[i] = h;
                    notify("Preview: 0x%04x", h);
                }
            }
            usleep(100000); // 100ms
            if (iter % 100 == 0 && iter > 0)
                LOG("  ... monitoring (%d/300)", iter);
        }
    } else {
        LOG("\nNo non-player hair blocks found in ±128MB.");
        LOG("Trying wider scan or alternative approach...");

        // ================================================================
        // PART 4: Alternative — scan for ANY new drawable with hair shaders
        // Look for the two known hair shader hashes in drawable material arrays
        // ================================================================
        LOG("\n=== ALTERNATIVE: Search for drawables with hair shaders ===");

        // The player ped's hair drawable is at the pointer in slot 1 +0x20
        uint64_t player_drw = rq(player_hair + 0x20);
        LOG("Player hair drawable: 0x%llx", (unsigned long long)player_drw);

        // Also try: search the eboot .data for a ped pool / ped array
        // Look for arrays of pointers near ped_region
        LOG("\n=== SEARCHING FOR PED POOL IN EBOOT .DATA ===");
        uint8_t *dbuf = malloc(0x10000);
        if (dbuf) {
            // Scan eboot data section 0xD000000 to 0xE000000
            int pool_candidates = 0;
            for (uint64_t daddr = g_base + 0xD000000; daddr < g_base + 0xE000000; daddr += 0x10000) {
                if (rd(daddr, dbuf, 0x10000)) continue;
                // Look for clusters of pointers into ped region
                for (int off = 0; off + 64 <= 0x10000; off += 8) {
                    int consecutive_ptrs = 0;
                    for (int j = 0; j < 64; j += 8) {
                        uint64_t p;
                        memcpy(&p, dbuf + off + j, 8);
                        if (p >= ped_region_lo && p < ped_region_hi)
                            consecutive_ptrs++;
                    }
                    if (consecutive_ptrs >= 3) {
                        LOG("  Cluster of %d ped-region ptrs at RVA 0x%llx:",
                            consecutive_ptrs,
                            (unsigned long long)(daddr + off - g_base));
                        for (int j = 0; j < 64; j += 8) {
                            uint64_t p;
                            memcpy(&p, dbuf + off + j, 8);
                            if (is_ptr(p)) {
                                uint64_t pvt = rq(p);
                                LOG("    +%d: 0x%llx (vt RVA 0x%llx)",
                                    j, (unsigned long long)p,
                                    is_ptr(pvt) ? (unsigned long long)(pvt - g_base) : 0ull);
                            }
                        }
                        pool_candidates++;
                        if (pool_candidates >= 10) goto pool_done;
                    }
                }
            }
            pool_done:
            free(dbuf);
        }
    }

    // ================================================================
    // PART 5: Also check: does the player ped have a "clone" pointer?
    // Read ped negative offsets and large positive offsets
    // ================================================================
    LOG("\n=== CHECKING PED SURROUNDING MEMORY ===");

    // Check ped-0x1000 to ped+0x5000 for pointers to other ped-like objects
    LOG("Scanning ped-0x1000 to ped+0x5000 for ped-region pointers...");
    for (int off = -0x1000; off < 0x5000; off += 8) {
        uint64_t p = rq(ped + off);
        if (!is_ptr(p) || p < ped_region_lo || p >= ped_region_hi) continue;
        if (p == ped) continue; // skip self-refs

        // Check if target has component-like structure
        uint64_t tvt = rq(p);
        if (tvt == ACTIVE_VT) {
            uint8_t tcid;
            rd(p + 0x9C, &tcid, 1);
            uint32_t th;
            rd(p + 0xF8, &th, 4);
            LOG("  ped+0x%x → 0x%llx: active comp block, cid=0x%02x hash=0x%04x",
                off, (unsigned long long)p, tcid, th);
        }

        // Check if target is a structure containing ped pointers
        uint64_t sub0 = rq(p);
        uint64_t sub1 = rq(p + 8);
        if (sub0 >= ped_region_lo && sub0 < ped_region_hi &&
            sub1 >= ped_region_lo && sub1 < ped_region_hi) {
            LOG("  ped+0x%x → 0x%llx: contains 2+ ped-region ptrs (sub0=0x%llx sub1=0x%llx)",
                off, (unsigned long long)p,
                (unsigned long long)sub0, (unsigned long long)sub1);
        }
    }

    LOG("\n=== SUMMARY ===");
    LOG("Non-player hair blocks found: %d", n_hits);
    for (int i = 0; i < n_hits; i++) {
        LOG("  [%d] @ 0x%llx hash=0x%04x", i,
            (unsigned long long)hair_hits[i], hair_hashes[i]);
    }

    notify("Preview Hunter: %d non-player hair blocks", n_hits);
    LOG("\n=== DONE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
