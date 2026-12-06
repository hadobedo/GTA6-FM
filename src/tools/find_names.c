// find_names.c — Search game memory near the item table for joaat(drawable_name) values.
// Also follows pointers from the ped's hair component to find item data structures.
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
#define LOG_FILE     "/data/find_names.log"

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

static uint32_t joaat_lc(const char *s) {
    uint32_t h = 0;
    for (; *s; s++) {
        uint8_t c = (uint8_t)*s;
        if (c >= 'A' && c <= 'Z') c += 32;
        h += c; h += h << 10; h ^= h >> 6;
    }
    h += h << 3; h ^= h >> 11; h += h << 15;
    return h;
}

/* A few distinctive hair drawable names and their joaat hashes */
static struct { const char *name; uint32_t joaat; } PROBES[] = {
    { "hairbuzz_mr1_000_buzzcut_l00_non_non_n_full", 0 },
    { "hairbuzz_mr1_001_buzzcut_l00_non_non_n_full", 0 },
    { "hairbraid_fr1_000_braided_l05_non_non_n_full", 0 },
    { "hairbraid_fr1_001_braided_l06_non_non_n_full", 0 },
    { "hairafro_mr1_000_curly_l03_non_non_n_full", 0 },
    { "hairafro_mr1_001_curly_l03_non_non_n_full", 0 },
    { "hairponytail_fr1_000_straight_l06_non_non_n_full", 0 },
    { "hairbob_fr1_000_straight_l03_non_non_n_full", 0 },
};
#define N_PROBES (sizeof(PROBES)/sizeof(PROBES[0]))

#define CHUNK 0x10000u

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("find_names starting");
    notify("FindNames: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    /* Compute joaat hashes */
    for (int i = 0; i < (int)N_PROBES; i++) {
        PROBES[i].joaat = joaat_lc(PROBES[i].name);
        LOG("  Probe[%d]: %s -> 0x%08x (&0xFFFF=0x%04x)",
            i, PROBES[i].name, PROBES[i].joaat, PROBES[i].joaat & 0xFFFF);
    }

    /* Step 1: Follow ped hair pointers */
    uint64_t ped = rq(g_base + RVA_PED);
    LOG("\nped @ 0x%llx", (unsigned long long)ped);

    if (ped) {
        uint64_t hair_blk = ped + 0x100;
        uint32_t style_hash = 0;
        rd(hair_blk + 0xF8, &style_hash, 4);
        LOG("Hair style_hash: 0x%04x", style_hash & 0xFFFF);

        /* Follow ALL pointers from hair block */
        uint8_t hblk[0x100];
        if (!rd(hair_blk, hblk, 0x100)) {
            for (int off = 0; off < 0x100; off += 8) {
                uint64_t ptr;
                memcpy(&ptr, hblk + off, 8);
                if (ptr < 0x100000000ull || ptr > 0x80000000000ull || (ptr & 3)) continue;

                /* Dump what this pointer leads to */
                uint8_t sub[1024];
                if (!rd(ptr, sub, 1024)) {
                    LOG("\n  hair_blk+0x%02x -> 0x%llx:", off, (unsigned long long)ptr);

                    /* Check for joaat probe hits */
                    for (int s = 0; s + 4 <= 1024; s += 4) {
                        uint32_t v32;
                        memcpy(&v32, sub + s, 4);
                        for (int p = 0; p < (int)N_PROBES; p++) {
                            if (v32 == PROBES[p].joaat) {
                                LOG("    *** JOAAT HIT at [+0x%03x]: 0x%08x = %s",
                                    s, v32, PROBES[p].name);
                            }
                        }
                    }

                    /* Check for part_ids (known needle value) */
                    for (int s = 0; s + 8 <= 1024; s += 8) {
                        uint64_t v64;
                        memcpy(&v64, sub + s, 8);
                        if (v64 == 0x0688658c9f836075ull ||
                            v64 == 0x31c37a5e458b6043ull ||
                            v64 == 0x11ca185451500003ull) {
                            LOG("    *** PART_ID HIT at [+0x%03x]: 0x%016llx",
                                s, (unsigned long long)v64);
                        }
                    }

                    /* Hex dump first 256 bytes */
                    for (int s = 0; s < 256 && s < 1024; s += 16) {
                        LOG("    +%03x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                            s, sub[s],sub[s+1],sub[s+2],sub[s+3],
                            sub[s+4],sub[s+5],sub[s+6],sub[s+7],
                            sub[s+8],sub[s+9],sub[s+10],sub[s+11],
                            sub[s+12],sub[s+13],sub[s+14],sub[s+15]);
                    }

                    /* Follow secondary pointers */
                    for (int s = 0; s + 8 <= 256; s += 8) {
                        uint64_t p2;
                        memcpy(&p2, sub + s, 8);
                        if (p2 < 0x100000000ull || p2 > 0x80000000000ull || (p2 & 3)) continue;

                        uint8_t sub2[256];
                        if (!rd(p2, sub2, 256)) {
                            /* Check for joaat */
                            for (int t = 0; t + 4 <= 256; t += 4) {
                                uint32_t v32;
                                memcpy(&v32, sub2 + t, 4);
                                for (int q = 0; q < (int)N_PROBES; q++) {
                                    if (v32 == PROBES[q].joaat) {
                                        LOG("    *** L2 JOAAT at [+0x%02x]->[+0x%02x]: 0x%08x = %s",
                                            s, t, v32, PROBES[q].name);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Step 2: Scan 16 MB around the item table for joaat values */
    LOG("\n=== Scanning heap near item table for joaat values ===");
    uint64_t table_center = 0x1001da0000ull;
    uint64_t scan_start = table_center - 0x800000ull;  /* 8 MB before */
    uint64_t scan_end   = table_center + 0x800000ull;  /* 8 MB after */

    uint8_t *buf = malloc(CHUNK);
    if (!buf) { LOG("malloc failed"); goto done; }

    int total_hits = 0;
    for (uint64_t addr = scan_start; addr < scan_end; addr += CHUNK) {
        if (rd(addr, buf, CHUNK)) continue;

        for (size_t off = 0; off + 4 <= CHUNK; off += 4) {
            uint32_t v;
            memcpy(&v, buf + off, 4);
            for (int p = 0; p < (int)N_PROBES; p++) {
                if (v != PROBES[p].joaat) continue;

                uint64_t hit = addr + off;
                LOG("  HIT probe[%d] = 0x%08x at 0x%llx (%s)",
                    p, v, (unsigned long long)hit, PROBES[p].name);

                /* Dump context around the hit */
                uint64_t ctx_start = hit >= 64 ? hit - 64 : addr;
                uint8_t ctx[192];
                if (!rd(ctx_start, ctx, 192)) {
                    int ctx_off = (int)(hit - ctx_start);
                    for (int i = 0; i < 192; i += 16) {
                        char mark = (i <= ctx_off && ctx_off < i + 16) ? '>' : ' ';
                        LOG("  %c +%04x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                            mark, (int)(ctx_start - hit + i),
                            ctx[i],ctx[i+1],ctx[i+2],ctx[i+3],
                            ctx[i+4],ctx[i+5],ctx[i+6],ctx[i+7],
                            ctx[i+8],ctx[i+9],ctx[i+10],ctx[i+11],
                            ctx[i+12],ctx[i+13],ctx[i+14],ctx[i+15]);
                    }

                    /* Check for nearby part_ids or other probe hits */
                    for (int i = 0; i + 8 <= 192; i += 8) {
                        uint64_t v64;
                        memcpy(&v64, ctx + i, 8);
                        if (v64 == 0x0688658c9f836075ull ||
                            v64 == 0x31c37a5e458b6043ull ||
                            v64 == 0x11ca185451500003ull) {
                            LOG("    PART_ID at ctx+%02x: 0x%016llx",
                                i, (unsigned long long)v64);
                        }
                    }
                    for (int i = 0; i + 4 <= 192; i += 4) {
                        uint32_t v32;
                        memcpy(&v32, ctx + i, 4);
                        for (int q = 0; q < (int)N_PROBES; q++) {
                            if (v32 == PROBES[q].joaat && (int)(ctx_start + i - hit) != 0) {
                                LOG("    Other probe[%d] at ctx+%02x", q, i);
                            }
                        }
                    }
                }

                total_hits++;
                if (total_hits >= 100) goto scan_done;
            }
        }
    }
scan_done:
    free(buf);
    LOG("\nTotal joaat hits: %d", total_hits);

    /* Step 3: Also scan the eboot .data segment for the native table hash */
    LOG("\n=== Searching eboot for ITEMDATABASE native hash ===");
    uint64_t native_hash = 0x82cbe33bd59ef411ull;
    uint8_t *ebuf = malloc(CHUNK);
    if (ebuf) {
        for (uint64_t addr = g_base; addr < g_base + 0x10000000ull; addr += CHUNK) {
            if (rd(addr, ebuf, CHUNK)) continue;
            for (size_t off = 0; off + 8 <= CHUNK; off += 8) {
                uint64_t v;
                memcpy(&v, ebuf + off, 8);
                if (v == native_hash) {
                    LOG("  Native hash found at 0x%llx", (unsigned long long)(addr + off));
                }
            }
        }
        free(ebuf);
    }

    notify("FindNames: %d hits", total_hits);

done:
    if (g_log) fclose(g_log);
    return 0;
}
