// hair_table.c — Probe the global drawable hash table structure
// Found at RVA ~0xDEC0000 containing all equipped drawable hashes sorted.
// Dump context around specific hash entries to understand the table format.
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
#define LOG_FILE     "/data/hair_table.log"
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

static void dump_hex(uint64_t addr, int size) {
    uint8_t *buf = malloc(size);
    if (!buf) return;
    if (rd(addr, buf, size)) { LOG("  FAILED read at 0x%llx", (unsigned long long)addr); free(buf); return; }
    for (int i = 0; i < size; i += 16) {
        char line[256]; int pos = snprintf(line, sizeof line, "  %llx:", (unsigned long long)(addr + i));
        for (int j = 0; j < 16 && i+j < size; j++)
            pos += snprintf(line+pos, sizeof(line)-pos, " %02x", buf[i+j]);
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

// Search for a 32-bit value in a region, return address of first match
static uint64_t find_u32(uint64_t start, uint64_t end, uint32_t needle) {
    uint8_t *buf = malloc(0x10000);
    if (!buf) return 0;
    for (uint64_t a = start; a < end; a += 0x10000) {
        size_t len = 0x10000;
        if (a + len > end) len = (size_t)(end - a);
        if (rd(a, buf, len)) continue;
        for (size_t off = 0; off + 4 <= len; off += 4) {
            uint32_t v;
            memcpy(&v, buf + off, 4);
            if (v == needle) { free(buf); return a + off; }
        }
    }
    free(buf);
    return 0;
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_table starting");
    notify("Hair Table: probing...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = rq(g_base + RVA_PED);
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // === PART 1: Get a known hair hash from active component ===
    // First, check slot 1 (the hair slot) even if inactive
    uint8_t slot1[0x100];
    rd(ped + 0x100, slot1, 0x100);
    uint32_t hair_hash;
    memcpy(&hair_hash, slot1 + 0xF8, 4);
    uint64_t slot1_vt;
    memcpy(&slot1_vt, slot1, 8);
    LOG("Hair slot (1): vt_rva=0x%llx hash=0x%04x %s",
        is_ptr(slot1_vt) ? (unsigned long long)(slot1_vt - g_base) : 0ull,
        hair_hash,
        (is_ptr(slot1_vt) && (slot1_vt - g_base) == ACTIVE_VT_RVA) ? "ACTIVE" : "inactive");

    // Get some active hashes for reference
    uint32_t ref_hashes[8];
    int n_ref = 0;
    for (int b = 0; b < 64 && n_ref < 8; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt) || (vt - g_base) != ACTIVE_VT_RVA) continue;
        uint32_t h;
        rd(blk + 0xF8, &h, 4);
        if (h != 0) ref_hashes[n_ref++] = h;
    }

    // === PART 2: Find exact addresses in the main table (RVA 0xDEC0000-0xDF30000) ===
    LOG("\n=== PROBING GLOBAL DRAWABLE TABLE (RVA 0xDEC0000-0xDF30000) ===");

    // Find the first reference hash in this region
    for (int i = 0; i < n_ref && i < 3; i++) {
        uint64_t addr = find_u32(g_base + 0xDEC0000, g_base + 0xDF30000, ref_hashes[i]);
        if (addr) {
            LOG("\nHash 0x%04x found at 0x%llx (RVA 0x%llx):",
                ref_hashes[i], (unsigned long long)addr, (unsigned long long)(addr - g_base));
            // Dump 256 bytes centered on the hit
            uint64_t dump_start = addr >= 128 ? addr - 128 : addr;
            dump_hex(dump_start, 384);

            // Also look for structure: check alignment, nearby pointers
            LOG("\n  Checking if there's a structure header nearby:");
            // Walk backwards to find the start of the structure
            for (int back = 4; back <= 128; back += 4) {
                uint64_t test = rq(addr - back);
                if (is_ptr(test)) {
                    uint64_t tvt = rq(test);
                    LOG("    addr-0x%x: ptr 0x%llx (vt RVA 0x%llx)",
                        back, (unsigned long long)test,
                        is_ptr(tvt) ? (unsigned long long)(tvt - g_base) : 0ull);
                }
            }
        } else {
            LOG("\nHash 0x%04x NOT FOUND in main table region", ref_hashes[i]);
        }
    }

    // === PART 3: Look for the HAIR hash specifically ===
    LOG("\n=== SEARCHING FOR HAIR HASH 0x%04x IN TABLE ===", hair_hash);
    if (hair_hash != 0) {
        // Search the main table region
        uint64_t addr = find_u32(g_base + 0xDEC0000, g_base + 0xDF30000, hair_hash);
        if (addr) {
            LOG("Hair hash 0x%04x at 0x%llx (RVA 0x%llx):",
                hair_hash, (unsigned long long)addr, (unsigned long long)(addr - g_base));
            uint64_t ds = addr >= 128 ? addr - 128 : addr;
            dump_hex(ds, 384);
        }

        // Also search the duplicate table
        uint64_t addr2 = find_u32(g_base + 0xDEF0000, g_base + 0xE000000, hair_hash);
        if (addr2) {
            LOG("\nAlso found in duplicate table at 0x%llx (RVA 0x%llx)",
                (unsigned long long)addr2, (unsigned long long)(addr2 - g_base));
        }
    }

    // === PART 4: Try to find the table header / metadata ===
    LOG("\n=== TABLE REGION HEADER (start of RVA 0xDEC0000) ===");
    dump_hex(g_base + 0xDEC0000, 256);

    // Check if there's a table pointer in the eboot that references this region
    // The table might be referenced by a global pointer at a known location
    uint64_t table_addr = g_base + 0xDEC0000;
    LOG("\n=== SEARCHING FOR POINTER TO TABLE REGION ===");
    // Search .data/.bss section for pointers into the table region
    {
        uint8_t *buf = malloc(0x10000);
        if (buf) {
            int found = 0;
            for (uint64_t a = g_base + 0xD000000; a < g_base + 0xE000000 && found < 20; a += 0x10000) {
                if (rd(a, buf, 0x10000)) continue;
                for (size_t off = 0; off + 8 <= 0x10000; off += 8) {
                    uint64_t p;
                    memcpy(&p, buf + off, 8);
                    if (p >= table_addr && p < table_addr + 0x100000) {
                        LOG("  ptr to table at 0x%llx (RVA 0x%llx) → 0x%llx (table+0x%llx)",
                            (unsigned long long)(a + off), (unsigned long long)(a + off - g_base),
                            (unsigned long long)p, (unsigned long long)(p - table_addr));
                        found++;
                    }
                }
            }
            free(buf);
            if (found == 0) LOG("  No pointers to table region found in .data section");
        }
    }

    // === PART 5: Look at the ped's own component variation system ===
    // Follow ped → component manager → variation table chain
    LOG("\n=== PED COMPONENT VARIATION CHAIN ===");

    // In RAGE, CPed has CPedModelInfo at some offset
    // CPedModelInfo has the drawable data arrays
    // Let's try following pointers from the ped

    // Check ped offsets 0x200-0x300 for the component manager
    for (int off = 0x200; off < 0x400; off += 8) {
        uint64_t p = rq(ped + off);
        if (!is_ptr(p)) continue;
        uint64_t pvt = rq(p);
        if (!is_ptr(pvt)) continue;
        uint64_t pvt_rva = pvt - g_base;

        // Look for objects that contain small arrays of variation data
        uint8_t test[64];
        if (rd(p, test, 64)) continue;

        // Check if this has an array of small-int pairs (drawable_id, texture_id)
        int pairs = 0;
        for (int i = 8; i < 48; i += 8) {
            uint32_t a2, b2;
            memcpy(&a2, test + i, 4);
            memcpy(&b2, test + i + 4, 4);
            if (a2 < 50 && b2 < 50) pairs++;
        }

        if (pairs >= 2) {
            LOG("  ped+0x%x → 0x%llx (vt RVA 0x%llx) has %d small-int pairs:",
                off, (unsigned long long)p, (unsigned long long)pvt_rva, pairs);
            dump_hex(p, 128);
        }
    }

    // === PART 6: Examine the hash in hair slot more carefully ===
    // Even though hair is inactive, the hash field still has a value
    // Try to find what drawable assets are associated with it
    LOG("\n=== HAIR SLOT DETAILS ===");
    LOG("Hair slot hex dump:");
    dump_hex(ped + 0x100, 0x100);

    // Check all inactive slots for their hashes
    LOG("\nInactive slot hashes:");
    for (int b = 0; b < 64; b++) {
        uint64_t blk = ped + (uint64_t)b * 0x100;
        uint64_t vt = rq(blk);
        if (!is_ptr(vt)) continue;
        if ((vt - g_base) == ACTIVE_VT_RVA) continue; // skip active
        uint32_t h;
        rd(blk + 0xF8, &h, 4);
        LOG("  slot %2d: hash=0x%04x (inactive)", b, h);
    }

    notify("Hair Table: done!");
    LOG("\n=== DONE ===");

done:
    if (g_log) fclose(g_log);
    return 0;
}
