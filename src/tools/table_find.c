// table_find.c — Exhaustive search for RPF9 T-tables in game memory.
// Looks for 16 consecutive S-box permutations at any byte alignment.
// Also tries deriving tables from the Xbox .rdata offset relationship.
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
#define TABLES_SIZE  0x5000

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static volatile int g_kern_lock;
static inline void klock(void) { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
static inline void kunlock(void) { __sync_lock_release(&g_kern_lock); }

static void notify(const char *msg) {
    struct __attribute__((packed)) { int32_t f[11]; uint8_t use_icon; char message[1024]; char icon[1024]; char pad[1027]; } req;
    _Static_assert(sizeof(req) == 0xc30, "");
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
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

static int is_sbox(const uint8_t *data) {
    uint8_t seen[256];
    memset(seen, 0, 256);
    for (int i = 0; i < 256; i++) {
        if (seen[data[i]]) return 0;
        seen[data[i]] = 1;
    }
    return 1;
}

int main(void) {
    FILE *log = fopen("/data/table_find.log", "w");
    notify("TableFind: searching...");

    g_pid = find_gta();
    if (g_pid < 0) { fprintf(log, "game not found\n"); fclose(log); return 1; }
    fprintf(log, "game pid=%d\n", g_pid);

    uint64_t key_table = BASE + 0x9e67670;  // known from key_dump
    fprintf(log, "key table at 0x%llx (RVA 0x9e67670)\n", (unsigned long long)key_table);

    // Strategy 1: Check specific Xbox-relative offsets
    // On Xbox: keys at file offset 0x066e4940, tables should be near
    // PS5 key RVA = 0x9e67670
    // Xbox key file offset = 0x066e4940
    // If the relationship between tables and keys is preserved:
    // Tables are usually BEFORE keys in .rdata
    // Try offsets based on a reasonable range

    // Strategy 2: Byte-by-byte scan of the region around keys
    // Check every byte offset in a 32MB region centered on keys

    uint64_t scan_lo = key_table > 0x1000000 ? key_table - 0x1000000 : BASE;
    uint64_t scan_hi = key_table + 0x200000;  // 2MB after keys too

    fprintf(log, "byte-granularity scan from 0x%llx to 0x%llx\n",
        (unsigned long long)scan_lo, (unsigned long long)scan_hi);
    fflush(log);

    // Read larger chunks for efficiency
    #define CHUNK 0x10000  // 64KB
    uint8_t *chunk = malloc(CHUNK + 256);  // extra for boundary check
    int found = 0;

    for (uint64_t base = scan_lo; base < scan_hi && !found; base += CHUNK) {
        size_t need = CHUNK + 256;
        if (base + need > scan_hi + 256) need = scan_hi - base + 256;
        if (rd(base, chunk, need)) {
            fprintf(log, "  read failed at 0x%llx\n", (unsigned long long)base);
            continue;
        }

        for (size_t i = 0; i < CHUNK && !found; i++) {
            if (!is_sbox(chunk + i)) continue;

            // Found one S-box candidate at base+i. Check if next 15 are also S-boxes.
            uint64_t candidate = base + i;
            fprintf(log, "  S-box candidate at 0x%llx (RVA 0x%llx)\n",
                (unsigned long long)candidate, (unsigned long long)(candidate - BASE));

            // Need to read 16*256 = 4096 bytes from candidate
            uint8_t sboxes[4096];
            if (rd(candidate, sboxes, 4096)) continue;

            int count = 0;
            for (int s = 0; s < 16; s++) {
                if (is_sbox(sboxes + s * 256)) count++;
                else break;
            }

            if (count == 16) {
                fprintf(log, "  ** FOUND 16 consecutive S-boxes at 0x%llx (RVA 0x%llx) **\n",
                    (unsigned long long)candidate, (unsigned long long)(candidate - BASE));

                // Dump the full tables.bin (0x5000 bytes from this address)
                uint8_t *tables = malloc(TABLES_SIZE);
                if (!rd(candidate, tables, TABLES_SIZE)) {
                    FILE *tf = fopen("/data/tables.bin", "wb");
                    if (tf) {
                        fwrite(tables, 1, TABLES_SIZE, tf);
                        fclose(tf);
                        fprintf(log, "wrote tables.bin: %d bytes\n", TABLES_SIZE);
                        found = 1;
                    }
                }
                free(tables);
            } else {
                fprintf(log, "    only %d consecutive S-boxes, skipping\n", count);
            }
        }

        if (((base - scan_lo) % 0x400000) == 0) {
            fprintf(log, "  ... at RVA 0x%llx\n", (unsigned long long)(base - BASE));
            fflush(log);
        }
    }

    if (!found) {
        // Strategy 3: Maybe the tables are NOT near the keys.
        // Scan ALL of .rdata (wider range)
        fprintf(log, "\nnot near keys. scanning full .rdata range...\n");
        fflush(log);

        // .rdata could span a large area. Let's scan from 0x2000000 to key_table
        uint64_t wide_lo = BASE + 0x2000000;  // 32MB from base
        uint64_t wide_hi = key_table - 0x1000000;  // stop 16MB before keys (already scanned that)

        fprintf(log, "wide scan: 0x%llx to 0x%llx\n",
            (unsigned long long)wide_lo, (unsigned long long)wide_hi);
        fflush(log);

        // For speed, go back to page-aligned checks (every 16 bytes)
        for (uint64_t base = wide_lo; base < wide_hi && !found; base += CHUNK) {
            if (rd(base, chunk, CHUNK + 256)) continue;

            for (size_t i = 0; i < CHUNK && !found; i += 16) {
                if (!is_sbox(chunk + i)) continue;

                uint64_t candidate = base + i;
                uint8_t sboxes[4096];
                if (rd(candidate, sboxes, 4096)) continue;

                int count = 0;
                for (int s = 0; s < 16; s++) {
                    if (is_sbox(sboxes + s * 256)) count++;
                    else break;
                }

                if (count >= 8) {
                    fprintf(log, "  found %d consecutive S-boxes at RVA 0x%llx\n",
                        count, (unsigned long long)(candidate - BASE));

                    if (count == 16) {
                        uint8_t *tables = malloc(TABLES_SIZE);
                        if (!rd(candidate, tables, TABLES_SIZE)) {
                            FILE *tf = fopen("/data/tables.bin", "wb");
                            if (tf) {
                                fwrite(tables, 1, TABLES_SIZE, tf);
                                fclose(tf);
                                fprintf(log, "wrote tables.bin: %d bytes\n", TABLES_SIZE);
                                found = 1;
                            }
                        }
                        free(tables);
                    }
                }
            }

            if (((base - wide_lo) % 0x2000000) == 0) {
                fprintf(log, "  ... wide at RVA 0x%llx\n", (unsigned long long)(base - BASE));
                fflush(log);
            }
        }
    }

    if (!found) {
        fprintf(log, "T-tables NOT found anywhere!\n");
        notify("TableFind: NOT FOUND");
    } else {
        notify("TableFind: tables.bin written!");
    }

    fprintf(log, "\ndone.\n");
    fclose(log);
    free(chunk);
    return 0;
}
