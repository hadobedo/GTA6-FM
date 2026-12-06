// find_strings.c — Search game memory for literal drawable name strings.
// Instead of searching for joaat hashes, search for the actual ASCII strings.
// Also does a wider eboot scan for the ITEMDATABASE native hash.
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
#define LOG_FILE     "/data/find_strings.log"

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

/* Boyer-Moore-Horspool substring search in a buffer */
static const uint8_t *bm_search(const uint8_t *hay, size_t hlen,
                                  const uint8_t *needle, size_t nlen) {
    if (nlen == 0 || nlen > hlen) return NULL;
    size_t skip[256];
    for (int i = 0; i < 256; i++) skip[i] = nlen;
    for (size_t i = 0; i < nlen - 1; i++) skip[needle[i]] = nlen - 1 - i;
    size_t i = nlen - 1;
    while (i < hlen) {
        size_t j = nlen - 1;
        size_t k = i;
        while (hay[k] == needle[j]) {
            if (j == 0) return hay + k;
            j--; k--;
        }
        i += skip[hay[i]];
    }
    return NULL;
}

/* Probe strings — distinctive substrings to search for */
static const char *PROBES[] = {
    "hairbuzz_mr1_000",
    "hairbraid_fr1_000",
    "hairafro_mr1_000",
    "hairponytail_fr1_000",
    "hairbob_fr1_000",
    "haircornrow_mr1_000",
    "hairdread_mr1_000",
    "hairfade_mr1_000",
};
#define N_PROBES 8

#define CHUNK 0x10000u

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("find_strings starting");
    notify("FindStrings: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    uint8_t *buf = malloc(CHUNK + 256);
    if (!buf) { LOG("malloc failed"); goto done; }

    /* ===== PART 1: Search eboot region for strings ===== */
    LOG("\n=== Searching eboot (0x%llx - 0x%llx) for strings ===",
        (unsigned long long)g_base, (unsigned long long)(g_base + 0x20000000ull));

    int eboot_hits = 0;
    uint64_t native_hash = 0x82cbe33bd59ef411ull;
    int native_found = 0;

    for (uint64_t addr = g_base; addr < g_base + 0x20000000ull; addr += CHUNK) {
        if (rd(addr, buf, CHUNK + 256)) {
            /* Silently skip unreadable pages */
            continue;
        }

        /* Search for native hash in this chunk */
        if (!native_found) {
            for (size_t off = 0; off + 8 <= CHUNK; off += 8) {
                uint64_t v;
                memcpy(&v, buf + off, 8);
                if (v == native_hash) {
                    LOG("  NATIVE HASH at eboot+0x%llx (abs 0x%llx)",
                        (unsigned long long)(addr + off - g_base),
                        (unsigned long long)(addr + off));
                    native_found = 1;
                }
            }
        }

        /* Search for probe strings */
        for (int p = 0; p < N_PROBES; p++) {
            size_t plen = strlen(PROBES[p]);
            const uint8_t *hit = bm_search(buf, CHUNK + 256, (const uint8_t *)PROBES[p], plen);
            while (hit) {
                size_t off = (size_t)(hit - buf);
                if (off < CHUNK) {
                    uint64_t hit_addr = addr + off;
                    /* Read the full string at this location */
                    char full_str[256];
                    memset(full_str, 0, 256);
                    rd(hit_addr, full_str, 255);
                    full_str[255] = 0;
                    /* Truncate at first non-printable */
                    for (int i = 0; i < 255; i++) {
                        if (full_str[i] < 0x20 || full_str[i] > 0x7e) { full_str[i] = 0; break; }
                    }
                    LOG("  STRING at eboot+0x%llx: \"%s\"",
                        (unsigned long long)(hit_addr - g_base),
                        full_str);

                    /* Dump 64 bytes before the string to see if there's a part_id or pointer */
                    uint8_t ctx[64];
                    if (hit_addr >= 64 && !rd(hit_addr - 64, ctx, 64)) {
                        LOG("    context[-64..0]:");
                        for (int i = 0; i < 64; i += 16) {
                            LOG("      -%03x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                                64 - i,
                                ctx[i],ctx[i+1],ctx[i+2],ctx[i+3],
                                ctx[i+4],ctx[i+5],ctx[i+6],ctx[i+7],
                                ctx[i+8],ctx[i+9],ctx[i+10],ctx[i+11],
                                ctx[i+12],ctx[i+13],ctx[i+14],ctx[i+15]);
                        }
                    }

                    eboot_hits++;
                    if (eboot_hits >= 50) goto eboot_done;
                }
                /* Search for next occurrence */
                size_t next_start = off + 1;
                if (next_start + plen > CHUNK + 256) break;
                hit = bm_search(buf + next_start, CHUNK + 256 - next_start,
                                (const uint8_t *)PROBES[p], plen);
                if (hit) hit = NULL; /* Only report first per chunk to avoid spam */
            }
        }
    }
eboot_done:
    LOG("\nEboot string hits: %d, native hash found: %d", eboot_hits, native_found);

    /* ===== PART 2: Search heap regions for strings ===== */
    /* Game heap is around 0x10_00000000. Scan a wider range. */
    LOG("\n=== Searching heap (0x1000000000 - 0x1010000000) for strings ===");

    int heap_hits = 0;
    /* Scan in larger strides but be thorough */
    for (uint64_t addr = 0x1000000000ull; addr < 0x1010000000ull; addr += CHUNK) {
        if (rd(addr, buf, CHUNK + 256)) continue;

        for (int p = 0; p < N_PROBES; p++) {
            size_t plen = strlen(PROBES[p]);
            const uint8_t *hit = bm_search(buf, CHUNK + 256, (const uint8_t *)PROBES[p], plen);
            if (hit) {
                size_t off = (size_t)(hit - buf);
                if (off < CHUNK) {
                    uint64_t hit_addr = addr + off;
                    char full_str[256];
                    memset(full_str, 0, 256);
                    rd(hit_addr, full_str, 255);
                    full_str[255] = 0;
                    for (int i = 0; i < 255; i++) {
                        if (full_str[i] < 0x20 || full_str[i] > 0x7e) { full_str[i] = 0; break; }
                    }
                    LOG("  STRING at heap 0x%llx: \"%s\"",
                        (unsigned long long)hit_addr, full_str);

                    /* Dump context around the string */
                    uint8_t ctx[128];
                    if (hit_addr >= 64 && !rd(hit_addr - 64, ctx, 128)) {
                        LOG("    context[-64..+64]:");
                        for (int i = 0; i < 128; i += 16) {
                            char mark = (i >= 56 && i <= 72) ? '>' : ' ';
                            LOG("    %c%03x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                                mark, (int)(i - 64),
                                ctx[i],ctx[i+1],ctx[i+2],ctx[i+3],
                                ctx[i+4],ctx[i+5],ctx[i+6],ctx[i+7],
                                ctx[i+8],ctx[i+9],ctx[i+10],ctx[i+11],
                                ctx[i+12],ctx[i+13],ctx[i+14],ctx[i+15]);
                        }
                    }

                    heap_hits++;
                    if (heap_hits >= 100) goto heap_done;
                }
            }
        }
    }
heap_done:
    LOG("\nHeap string hits: %d", heap_hits);

    /* ===== PART 3: Also search the high heap area (ped region) ===== */
    LOG("\n=== Searching ped heap (0x1100000000 - 0x1120000000) for strings ===");

    int ped_hits = 0;
    for (uint64_t addr = 0x1100000000ull; addr < 0x1120000000ull; addr += CHUNK) {
        if (rd(addr, buf, CHUNK + 256)) continue;

        for (int p = 0; p < N_PROBES; p++) {
            size_t plen = strlen(PROBES[p]);
            const uint8_t *hit = bm_search(buf, CHUNK + 256, (const uint8_t *)PROBES[p], plen);
            if (hit) {
                size_t off = (size_t)(hit - buf);
                if (off < CHUNK) {
                    uint64_t hit_addr = addr + off;
                    char full_str[256];
                    memset(full_str, 0, 256);
                    rd(hit_addr, full_str, 255);
                    full_str[255] = 0;
                    for (int i = 0; i < 255; i++) {
                        if (full_str[i] < 0x20 || full_str[i] > 0x7e) { full_str[i] = 0; break; }
                    }
                    LOG("  STRING at ped-heap 0x%llx: \"%s\"",
                        (unsigned long long)hit_addr, full_str);

                    ped_hits++;
                    if (ped_hits >= 100) goto ped_done;
                }
            }
        }
    }
ped_done:
    LOG("\nPed heap string hits: %d", ped_hits);

    free(buf);

    LOG("\n=== SUMMARY ===");
    LOG("Eboot strings: %d, Native hash: %s", eboot_hits, native_found ? "FOUND" : "not found");
    LOG("Heap strings: %d", heap_hits);
    LOG("Ped-heap strings: %d", ped_hits);

    notify("FindStr: eb=%d heap=%d ped=%d nat=%d", eboot_hits, heap_hits, ped_hits, native_found);

done:
    if (g_log) fclose(g_log);
    return 0;
}
