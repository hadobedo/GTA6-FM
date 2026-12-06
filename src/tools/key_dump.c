// key_dump.c — Scan game memory for RPF9 cipher key table and T-tables.
// Searches .rdata for key family magic 0x4E3B9B8E, then dumps keys.bin and tables.bin.
// Output: /data/keys.bin, /data/tables.bin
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
#define KEY_BLOB_SIZE 0x10F4
#define KEY_STRIDE    0x1100
#define TABLES_SIZE   0x5000
#define MAX_KEYS      22

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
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

// Known key family magics
static const uint8_t families[][4] = {
    {0x8E, 0x9B, 0x3B, 0x4E},  // primary (9 keys)
    {0x5D, 0xCE, 0x18, 0x27},  // secondary (8 keys)
    {0x7E, 0x53, 0x31, 0x41},  // 1 key
    {0x50, 0x4F, 0x86, 0x5E},  // 1 key
    {0x44, 0xAB, 0x24, 0x6F},  // 1 key
    {0xFB, 0x4B, 0xF4, 0x3F},  // 1 key
    {0xAA, 0x38, 0xAA, 0x57},  // 1 key
};

int main(void) {
    FILE *log = fopen("/data/key_dump.log", "w");
    notify("KeyDump: scanning for RPF9 keys...");

    g_pid = find_gta();
    if (g_pid < 0) {
        fprintf(log, "game not found\n");
        fclose(log);
        return 1;
    }
    fprintf(log, "game pid=%d\n", g_pid);

    // Scan .rdata region for the primary key family magic.
    // The eboot .rdata is typically after .text. We know RVA_PED=0xDCDBCB0 is in .data,
    // so .rdata should be somewhere between ~0x4000000 and ~0xD000000 from base.
    // We'll scan in 4KB pages looking for the magic bytes.

    uint64_t scan_start = g_base + 0x4000000;  // ~64MB into the binary
    uint64_t scan_end   = g_base + 0xE000000;  // ~224MB
    uint64_t found_addr = 0;
    int found_count = 0;

    uint8_t page[4096];
    uint8_t magic[4] = {0x8E, 0x9B, 0x3B, 0x4E};

    fprintf(log, "scanning 0x%llx - 0x%llx for key magic...\n",
        (unsigned long long)scan_start, (unsigned long long)scan_end);
    fflush(log);

    for (uint64_t addr = scan_start; addr < scan_end; addr += 4096) {
        if (rd(addr, page, 4096)) continue;

        for (int i = 0; i <= 4096 - 4; i++) {
            if (page[i] == magic[0] && page[i+1] == magic[1] &&
                page[i+2] == magic[2] && page[i+3] == magic[3]) {

                uint64_t hit = addr + i;
                fprintf(log, "  magic hit at 0x%llx (RVA 0x%llx)\n",
                    (unsigned long long)hit, (unsigned long long)(hit - g_base));
                fflush(log);

                // Verify: check if the NEXT key blob is at +KEY_STRIDE
                // Key 0 has 44 bytes gap instead of 12, so key 1 is at +0x1100+32=0x1120
                // But key 1 is family 7E533141, not 8E9B3B4E
                // Key 2 should be at key0 + 0x1100 + 32 + 0x1100 = key0 + 0x2220
                // Actually from forge9 docs: stride is 0x1100 except after key 0 (0x1100+32)
                // So key 2 is at key 0 + 0x1120 + 0x1100 = key 0 + 0x2220

                // Check key 2 (should also be primary family)
                uint8_t check[4];
                uint64_t key2_addr = hit + 0x1120 + 0x1100;
                if (!rd(key2_addr, check, 4)) {
                    if (check[0] == magic[0] && check[1] == magic[1] &&
                        check[2] == magic[2] && check[3] == magic[3]) {
                        fprintf(log, "  ** CONFIRMED key table! Key 2 at 0x%llx matches **\n",
                            (unsigned long long)key2_addr);
                        found_addr = hit;
                        found_count++;
                    }
                }
            }
        }

        if (found_addr) break;

        if (((addr - scan_start) % 0x1000000) == 0) {
            fprintf(log, "  ... scanned to RVA 0x%llx\n", (unsigned long long)(addr - g_base));
            fflush(log);
        }
    }

    if (!found_addr) {
        fprintf(log, "key table not found in scan range\n");
        notify("KeyDump: key table NOT found!");
        fclose(log);
        return 1;
    }

    fprintf(log, "\nKey table starts at 0x%llx (RVA 0x%llx)\n",
        (unsigned long long)found_addr, (unsigned long long)(found_addr - g_base));

    // Now dump all 22 key blobs
    // Layout: key0 at found_addr, key1 at +0x1120, then keys 2-21 at stride 0x1100
    uint64_t key_addrs[MAX_KEYS];
    key_addrs[0] = found_addr;
    key_addrs[1] = found_addr + 0x1120;  // key 0 has +32 extra bytes
    for (int i = 2; i < MAX_KEYS; i++) {
        key_addrs[i] = key_addrs[1] + (uint64_t)(i - 1) * KEY_STRIDE;
    }

    // Verify each key blob has a known family magic
    for (int i = 0; i < MAX_KEYS; i++) {
        uint8_t fam[4];
        if (rd(key_addrs[i], fam, 4)) {
            fprintf(log, "  key[%d]: read failed at 0x%llx\n", i, (unsigned long long)key_addrs[i]);
            continue;
        }
        int known = 0;
        for (int f = 0; f < 7; f++) {
            if (memcmp(fam, families[f], 4) == 0) { known = 1; break; }
        }
        fprintf(log, "  key[%2d] at 0x%llx: family %02x%02x%02x%02x %s\n",
            i, (unsigned long long)key_addrs[i],
            fam[0], fam[1], fam[2], fam[3],
            known ? "OK" : "UNKNOWN");
    }
    fflush(log);

    // Dump keys.bin: concatenate all 22 key blobs (each KEY_BLOB_SIZE bytes)
    FILE *kf = fopen("/data/keys.bin", "wb");
    if (!kf) {
        fprintf(log, "cannot create /data/keys.bin\n");
        fclose(log);
        return 1;
    }

    uint8_t *blob = malloc(KEY_BLOB_SIZE);
    int keys_written = 0;
    for (int i = 0; i < MAX_KEYS; i++) {
        if (!rd(key_addrs[i], blob, KEY_BLOB_SIZE)) {
            fwrite(blob, 1, KEY_BLOB_SIZE, kf);
            keys_written++;
        } else {
            fprintf(log, "  key[%d]: dump failed\n", i);
            memset(blob, 0, KEY_BLOB_SIZE);
            fwrite(blob, 1, KEY_BLOB_SIZE, kf);
        }
    }
    fclose(kf);
    free(blob);
    fprintf(log, "wrote keys.bin: %d keys (%d bytes)\n", keys_written, keys_written * KEY_BLOB_SIZE);

    // Now find and dump T-tables (0x5000 bytes)
    // T-tables are typically before the key table in .rdata.
    // They consist of 16 S-boxes (each 256 bytes = 0x1000 total) followed by
    // 16 T-tables (each 256*4=1024 bytes = 0x4000 total) = 0x5000 total.
    // The S-boxes start with a full permutation of 0x00-0xFF.

    // Search backwards from the key table for the S-box signature
    // An S-box is a 256-byte permutation of 0-255
    uint64_t tables_addr = 0;
    uint8_t sbox[256];

    // Wider backward scan: up to 16MB before the key table
    uint64_t back_start = found_addr > 0x1000000 ? found_addr - 0x1000000 : g_base;
    fprintf(log, "searching for T-tables from RVA 0x%llx to 0x%llx\n",
        (unsigned long long)(back_start - g_base), (unsigned long long)(found_addr - g_base));
    fflush(log);
    for (uint64_t off = back_start; off < found_addr; off += 0x100) {
        if (rd(off, sbox, 256)) continue;

        // Check if this looks like an S-box: each byte 0-255 should appear exactly once
        uint8_t seen[256];
        memset(seen, 0, 256);
        int valid = 1;
        for (int j = 0; j < 256; j++) {
            if (seen[sbox[j]]) { valid = 0; break; }
            seen[sbox[j]] = 1;
        }
        if (!valid) continue;

        // Check if the NEXT 256 bytes are also a permutation (second S-box)
        uint8_t sbox2[256];
        if (rd(off + 256, sbox2, 256)) continue;
        memset(seen, 0, 256);
        valid = 1;
        for (int j = 0; j < 256; j++) {
            if (seen[sbox2[j]]) { valid = 0; break; }
            seen[sbox2[j]] = 1;
        }
        if (!valid) continue;

        // Found consecutive S-boxes — verify we have 16 of them
        int sbox_count = 0;
        for (int s = 0; s < 16; s++) {
            uint8_t sb[256];
            if (rd(off + s * 256, sb, 256)) break;
            memset(seen, 0, 256);
            int ok = 1;
            for (int j = 0; j < 256; j++) {
                if (seen[sb[j]]) { ok = 0; break; }
                seen[sb[j]] = 1;
            }
            if (!ok) break;
            sbox_count++;
        }

        if (sbox_count == 16) {
            tables_addr = off;
            fprintf(log, "T-tables found at 0x%llx (RVA 0x%llx) — 16 consecutive S-boxes\n",
                (unsigned long long)off, (unsigned long long)(off - g_base));
            break;
        }
    }

    if (!tables_addr) {
        // Scan forward from key table end (16MB)
        fprintf(log, "forward scan from key table end...\n"); fflush(log);
        uint64_t search_end = key_addrs[MAX_KEYS-1] + KEY_BLOB_SIZE + 0x1000000;
        for (uint64_t off = key_addrs[MAX_KEYS-1] + KEY_BLOB_SIZE; off < search_end; off += 0x100) {
            if (rd(off, sbox, 256)) continue;
            uint8_t seen[256];
            memset(seen, 0, 256);
            int valid = 1;
            for (int j = 0; j < 256; j++) {
                if (seen[sbox[j]]) { valid = 0; break; }
                seen[sbox[j]] = 1;
            }
            if (!valid) continue;

            int sbox_count = 0;
            for (int s = 0; s < 16; s++) {
                uint8_t sb[256];
                if (rd(off + s * 256, sb, 256)) break;
                memset(seen, 0, 256);
                int ok = 1;
                for (int j = 0; j < 256; j++) {
                    if (seen[sb[j]]) { ok = 0; break; }
                    seen[sb[j]] = 1;
                }
                if (!ok) break;
                sbox_count++;
            }
            if (sbox_count == 16) {
                tables_addr = off;
                fprintf(log, "T-tables found at 0x%llx (RVA 0x%llx) — 16 S-boxes (forward scan)\n",
                    (unsigned long long)off, (unsigned long long)(off - g_base));
                break;
            }
        }
    }

    if (tables_addr) {
        FILE *tf = fopen("/data/tables.bin", "wb");
        if (tf) {
            uint8_t *tables = malloc(TABLES_SIZE);
            if (!rd(tables_addr, tables, TABLES_SIZE)) {
                fwrite(tables, 1, TABLES_SIZE, tf);
                fprintf(log, "wrote tables.bin: %d bytes\n", TABLES_SIZE);
            } else {
                fprintf(log, "tables.bin dump failed\n");
            }
            free(tables);
            fclose(tf);
        }
    } else {
        fprintf(log, "T-tables NOT found!\n");
    }

    char msg[128];
    snprintf(msg, sizeof msg, "KeyDump: %d keys, tables=%s",
        keys_written, tables_addr ? "found" : "NOT FOUND");
    notify(msg);
    fprintf(log, "\ndone.\n");
    fclose(log);
    return 0;
}
