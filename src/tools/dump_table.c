// dump_table.c — Dump the runtime item table containing part_id → style_hash mappings.
// The table is at ~0x1001da3000, 16-byte records: { u64 part_id, u32 index, u32 style_hash }
// We know entries have sequential indices 0x77xx-0x79xx.
// Strategy: dump a generous range and find exact boundaries from the index pattern.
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
#define LOG_FILE     "/data/dump_table.log"
#define BIN_FILE     "/data/dump_table.bin"

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;
static FILE *g_bin;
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

/* Known needle to verify we're in the right spot */
#define VERIFY_NEEDLE  0x0688658c9f836075ull  /* needle[7], known at 0x1001da33c0 */
#define VERIFY_ADDR    0x1001da33c0ull

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    g_bin = fopen(BIN_FILE, "wb");
    LOG("dump_table starting");
    notify("DumpTable: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    /* Verify the table is still at the known address */
    uint64_t verify_val = rq(VERIFY_ADDR);
    LOG("Verify: addr 0x%llx = 0x%llx (expect 0x%llx)",
        (unsigned long long)VERIFY_ADDR,
        (unsigned long long)verify_val,
        (unsigned long long)VERIFY_NEEDLE);
    if (verify_val != VERIFY_NEEDLE) {
        LOG("WARNING: Verification failed! Table may have moved.");
        /* Try to find it by scanning a smaller range around the expected area */
    }

    /* Also get the current ped hair style for cross-reference */
    uint64_t ped = rq(g_base + RVA_PED);
    if (ped) {
        uint32_t style_hash = 0;
        rd(ped + 0x100 + 0xF8, &style_hash, 4);
        LOG("Current hair style_hash: 0x%04x", style_hash & 0xFFFF);
    }

    /* Table structure: 16-byte records { u64 part_id, u32 index, u32 style_hash }
     * The index field has pattern: upper 16 bits = 0x0000, lower 16 bits = sequential
     * We'll scan backwards from VERIFY_ADDR to find table start, then forward to find end.
     */

    /* Step 1: Find table start by scanning backwards */
    uint64_t table_start = VERIFY_ADDR;
    for (int i = 0; i < 10000; i++) {
        uint64_t check_addr = VERIFY_ADDR - (uint64_t)(i + 1) * 16;
        uint8_t rec[16];
        if (rd(check_addr, rec, 16)) break;

        uint32_t idx, sh;
        memcpy(&idx, rec + 8, 4);
        memcpy(&sh, rec + 12, 4);

        /* Valid entry: index upper 16 = 0, lower 16 > 0, and either
         * style_hash is 0xFFFFFFFF or style_hash <= 0xFFFF */
        if ((idx >> 16) != 0) break;
        uint16_t idx_lo = idx & 0xFFFF;
        if (idx_lo == 0) break;
        if (sh != 0xFFFFFFFF && sh > 0xFFFF) break;

        table_start = check_addr;
    }

    /* Step 2: Find table end by scanning forwards from last known hit */
    uint64_t scan_fwd_start = 0x1001da5560ull; /* just past needle[5] */
    uint64_t table_end = scan_fwd_start;
    for (int i = 0; i < 10000; i++) {
        uint64_t check_addr = scan_fwd_start + (uint64_t)i * 16;
        uint8_t rec[16];
        if (rd(check_addr, rec, 16)) break;

        uint32_t idx, sh;
        memcpy(&idx, rec + 8, 4);
        memcpy(&sh, rec + 12, 4);

        if ((idx >> 16) != 0) break;
        uint16_t idx_lo = idx & 0xFFFF;
        if (idx_lo == 0) break;
        if (sh != 0xFFFFFFFF && sh > 0xFFFF) break;

        table_end = check_addr + 16;
    }

    uint64_t table_size = table_end - table_start;
    int n_entries = (int)(table_size / 16);
    LOG("Table: 0x%llx - 0x%llx (%d entries, %llu bytes)",
        (unsigned long long)table_start,
        (unsigned long long)table_end,
        n_entries,
        (unsigned long long)table_size);

    /* Step 3: Dump all entries */
    int n_hair = 0, n_hashed = 0;
    uint8_t *table_buf = malloc(table_size);
    if (!table_buf) {
        LOG("malloc failed for table (%llu bytes)", (unsigned long long)table_size);
        goto done;
    }

    /* Read in chunks */
    for (uint64_t off = 0; off < table_size; off += 0x10000) {
        uint64_t chunk = table_size - off;
        if (chunk > 0x10000) chunk = 0x10000;
        if (rd(table_start + off, table_buf + off, chunk)) {
            LOG("Read error at offset 0x%llx", (unsigned long long)off);
        }
    }

    /* Write raw binary for offline parsing */
    if (g_bin) {
        /* Header: start_addr(8), n_entries(4), pad(4) */
        fwrite(&table_start, 8, 1, g_bin);
        fwrite(&n_entries, 4, 1, g_bin);
        uint32_t pad = 0;
        fwrite(&pad, 4, 1, g_bin);
        fwrite(table_buf, 1, table_size, g_bin);
        fflush(g_bin);
    }

    /* Log entries with style_hash != 0xFFFFFFFF in a compact format */
    LOG("\n=== TABLE ENTRIES (style_hash != 0xFFFFFFFF) ===");
    for (int i = 0; i < n_entries; i++) {
        uint8_t *rec = table_buf + i * 16;
        uint64_t pid;
        uint32_t idx, sh;
        memcpy(&pid, rec, 8);
        memcpy(&idx, rec + 8, 4);
        memcpy(&sh, rec + 12, 4);

        if (sh == 0xFFFFFFFF) {
            n_hair++;
        } else {
            n_hashed++;
            LOG("  [%d] pid=0x%016llx idx=%u sh=0x%04x",
                i, (unsigned long long)pid, idx, sh);
        }
    }

    LOG("\n=== TABLE ENTRIES (style_hash == 0xFFFFFFFF) ===");
    for (int i = 0; i < n_entries; i++) {
        uint8_t *rec = table_buf + i * 16;
        uint64_t pid;
        uint32_t idx, sh;
        memcpy(&pid, rec, 8);
        memcpy(&idx, rec + 8, 4);
        memcpy(&sh, rec + 12, 4);

        if (sh == 0xFFFFFFFF) {
            LOG("  [%d] pid=0x%016llx idx=%u sh=NONE",
                i, (unsigned long long)pid, idx);
        }
    }

    LOG("\nTotal: %d entries, %d with style_hash, %d without (0xFFFFFFFF)",
        n_entries, n_hashed, n_hair);

    free(table_buf);
    notify("DumpTable: %d entries (%d hashed, %d none)", n_entries, n_hashed, n_hair);

done:
    if (g_bin) fclose(g_bin);
    if (g_log) fclose(g_log);
    return 0;
}
