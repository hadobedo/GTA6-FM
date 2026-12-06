// part_map.c — Search game memory for part_id values from the PSIN hair catalog.
// At each hit, dump surrounding bytes and check for joaat hashes of drawable names.
// Output: /data/part_map.log, /data/part_map.bin (raw hits)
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
#define LOG_FILE     "/data/part_map.log"
#define BIN_FILE     "/data/part_map.bin"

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

/* 10 distinctive part_ids from the hair catalog (entry 87) */
static const uint64_t NEEDLE[] = {
    0x31c37a5e458b6043ull, 0x11ca185451500003ull,
    0x1964c1f96617802aull, 0xba0e1e051a0b8023ull,
    0x5987bb7f3218803eull, 0xfe904c69d6f0e062ull,
    0xb97628114f5f4046ull, 0x0688658c9f836075ull,
    0xef2e5afa34eb005bull, 0xb0f5ab5decbdc029ull,
};
#define N_NEEDLES (sizeof(NEEDLE)/sizeof(NEEDLE[0]))

/* joaat lower 16 bits for a few drawable names (all unique) */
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

#define CHUNK     0x10000u   /* 64KB read chunks */
#define CTX_SIZE  512        /* bytes of context to dump around each hit */

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    g_bin = fopen(BIN_FILE, "wb");
    LOG("part_map starting");
    notify("PartMap: scanning...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    /* Step 1: Read the current hair style hash from the ped */
    uint64_t ped = rq(g_base + RVA_PED);
    LOG("ped @ 0x%llx", (unsigned long long)ped);
    if (ped) {
        uint64_t hair_blk = ped + 0x100;  /* slot 1 */
        uint32_t style_hash = 0;
        rd(hair_blk + 0xF8, &style_hash, 4);
        LOG("Current hair style_hash: 0x%04x", style_hash & 0xFFFF);

        /* Dump full hair block 0x100 bytes */
        uint8_t hblk[0x100];
        if (!rd(hair_blk, hblk, 0x100)) {
            LOG("Hair block raw dump:");
            for (int i = 0; i < 0x100; i += 16) {
                LOG("  +%03x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                    i, hblk[i],hblk[i+1],hblk[i+2],hblk[i+3],
                    hblk[i+4],hblk[i+5],hblk[i+6],hblk[i+7],
                    hblk[i+8],hblk[i+9],hblk[i+10],hblk[i+11],
                    hblk[i+12],hblk[i+13],hblk[i+14],hblk[i+15]);
            }
            /* Check every 8-byte aligned value for a needle match */
            for (int off = 0; off + 8 <= 0x100; off += 8) {
                uint64_t v;
                memcpy(&v, hblk + off, 8);
                for (int n = 0; n < (int)N_NEEDLES; n++) {
                    if (v == NEEDLE[n])
                        LOG("  ** part_id match at hair_block+%03x: 0x%llx", off, (unsigned long long)v);
                }
            }
        }

        /* Also follow pointers from the hair block and dump what they point to */
        for (int off = 0; off < 0x100; off += 8) {
            uint64_t p;
            memcpy(&p, hblk + off, 8);
            if (p >= 0x200000000ull && p < 0x80000000000ull && (p & 7) == 0) {
                uint8_t sub[256];
                if (!rd(p, sub, 256)) {
                    /* Check sub-object for part_ids */
                    for (int s = 0; s + 8 <= 256; s += 8) {
                        uint64_t sv;
                        memcpy(&sv, sub + s, 8);
                        for (int n = 0; n < (int)N_NEEDLES; n++) {
                            if (sv == NEEDLE[n])
                                LOG("  ** part_id at [hair_blk+%03x]->+%03x = 0x%llx",
                                    off, s, (unsigned long long)sv);
                        }
                    }
                }
            }
        }
    }

    /* Step 2: Scan heap regions for part_ids
     * PS5 game heap is typically 0x200000000..0x600000000 (16 GB range).
     * We scan in 64KB chunks, looking for any of our needle values.
     * When found, dump 512 bytes of context.
     */
    uint8_t *buf = malloc(CHUNK);
    if (!buf) { LOG("malloc failed"); goto done; }

    int total_hits = 0;
    /* Ped is at ~0x1118xxxxxx, so heap is in the 0x10_00000000 range.
     * Also scan the eboot data segment. */
    uint64_t ranges[][2] = {
        { g_base, g_base + 0x10000000ull },            /* eboot .data/.bss (~256MB) */
        { 0x1000000000ull, 0x1300000000ull },           /* main heap range (12 GB) */
    };
    int n_ranges = sizeof(ranges)/sizeof(ranges[0]);

    for (int ri = 0; ri < n_ranges && total_hits < 500; ri++) {
    uint64_t scan_start = ranges[ri][0];
    uint64_t scan_end   = ranges[ri][1];
    uint64_t last_report = scan_start;

    LOG("\nScanning range %d: 0x%llx - 0x%llx for %d needle values...",
        ri, (unsigned long long)scan_start, (unsigned long long)scan_end, (int)N_NEEDLES);

    for (uint64_t addr = scan_start; addr < scan_end && total_hits < 500; addr += CHUNK) {
        if (rd(addr, buf, CHUNK)) continue;

        /* Progress report every 256 MB */
        if (addr - last_report >= 0x10000000ull) {
            LOG("  ... at 0x%llx (%d hits so far)", (unsigned long long)addr, total_hits);
            last_report = addr;
        }

        for (size_t off = 0; off + 8 <= CHUNK; off += 8) {
            uint64_t val;
            memcpy(&val, buf + off, 8);
            for (int n = 0; n < (int)N_NEEDLES; n++) {
                if (val != NEEDLE[n]) continue;

                uint64_t hit_addr = addr + off;
                LOG("\n=== HIT: needle[%d]=0x%llx at addr=0x%llx ===",
                    n, (unsigned long long)NEEDLE[n], (unsigned long long)hit_addr);

                /* Read context: 256 before + 256 after */
                uint64_t ctx_start = hit_addr >= 256 ? hit_addr - 256 : addr;
                uint8_t ctx[CTX_SIZE];
                if (!rd(ctx_start, ctx, CTX_SIZE)) {
                    int ctx_off = (int)(hit_addr - ctx_start);

                    /* Hex dump the context */
                    for (int i = 0; i < CTX_SIZE; i += 16) {
                        int rel = i - ctx_off;
                        char mark = (i <= ctx_off && ctx_off < i + 16) ? '>' : ' ';
                        LOG("%c +%04x: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                            mark, i,
                            ctx[i],ctx[i+1],ctx[i+2],ctx[i+3],
                            ctx[i+4],ctx[i+5],ctx[i+6],ctx[i+7],
                            ctx[i+8],ctx[i+9],ctx[i+10],ctx[i+11],
                            ctx[i+12],ctx[i+13],ctx[i+14],ctx[i+15]);
                    }

                    /* Check for joaat-like u32 values (0x0000-0xFFFF range typical for style hashes) */
                    int j32_hits = 0;
                    for (int i = 0; i + 4 <= CTX_SIZE; i += 4) {
                        uint32_t v32;
                        memcpy(&v32, ctx + i, 4);
                        /* Style hash is joaat & 0xFFFF, usually nonzero */
                        if (v32 > 0 && v32 <= 0xFFFF && v32 != 0x1E00 /* kind=30 padding */) {
                            LOG("    u16-range value 0x%04x at ctx+%04x (abs 0x%llx)",
                                v32, i, (unsigned long long)(ctx_start + i));
                            j32_hits++;
                        }
                    }

                    /* Check for other needle hits in context */
                    for (int i = 0; i + 8 <= CTX_SIZE; i += 8) {
                        uint64_t cv;
                        memcpy(&cv, ctx + i, 8);
                        for (int m = 0; m < (int)N_NEEDLES; m++) {
                            if (cv == NEEDLE[m] && i != ctx_off)
                                LOG("    Other needle[%d] at ctx+%04x", m, i);
                        }
                    }

                    /* Write hit record to binary file:
                     * { u64 hit_addr, u64 needle_value, u8 ctx[512] }
                     */
                    if (g_bin) {
                        fwrite(&hit_addr, 8, 1, g_bin);
                        fwrite(&NEEDLE[n], 8, 1, g_bin);
                        fwrite(ctx, 1, CTX_SIZE, g_bin);
                        fflush(g_bin);
                    }
                }
                total_hits++;
                break;
            }
        }
    }

    } /* end for ri */

    free(buf);
    LOG("\nScan complete: %d total hits", total_hits);
    notify("PartMap: %d hits found", total_hits);

done:
    if (g_bin) fclose(g_bin);
    if (g_log) fclose(g_log);
    return 0;
}
