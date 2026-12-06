// dump_eboot.c — Dump eboot ELF headers and key sections for reverse engineering.
// First dumps the ELF header and program headers to find section boundaries,
// then dumps specific regions to /data/eboot_*.bin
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
#define LOG_FILE     "/data/dump_eboot.log"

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

/* ELF64 structures */
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define CHUNK 0x10000u

static int dump_region(uint64_t vaddr, uint64_t size, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint8_t *buf = malloc(CHUNK);
    if (!buf) { fclose(f); return -1; }

    uint64_t written = 0;
    for (uint64_t off = 0; off < size; off += CHUNK) {
        uint64_t chunk = size - off;
        if (chunk > CHUNK) chunk = CHUNK;
        if (rd(vaddr + off, buf, chunk)) {
            memset(buf, 0, chunk);
        }
        fwrite(buf, 1, chunk, f);
        written += chunk;
    }
    free(buf);
    fclose(f);
    return 0;
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("dump_eboot starting");
    notify("DumpEboot: starting...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    /* Read ELF header */
    Elf64_Ehdr ehdr;
    if (rd(g_base, &ehdr, sizeof(ehdr))) {
        LOG("Failed to read ELF header");
        goto done;
    }

    LOG("ELF: magic=%02x%02x%02x%02x type=%u machine=%u",
        ehdr.e_ident[0], ehdr.e_ident[1], ehdr.e_ident[2], ehdr.e_ident[3],
        ehdr.e_type, ehdr.e_machine);
    LOG("  entry=0x%llx phoff=0x%llx phnum=%u phentsize=%u",
        (unsigned long long)ehdr.e_entry,
        (unsigned long long)ehdr.e_phoff,
        ehdr.e_phnum, ehdr.e_phentsize);

    /* Read program headers */
    if (ehdr.e_phnum == 0 || ehdr.e_phentsize < sizeof(Elf64_Phdr)) {
        LOG("No valid program headers");
        goto done;
    }

    uint64_t text_start = 0, text_size = 0;
    uint64_t rodata_start = 0, rodata_size = 0;
    uint64_t data_start = 0, data_size = 0;

    for (int i = 0; i < ehdr.e_phnum && i < 32; i++) {
        Elf64_Phdr phdr;
        if (rd(g_base + ehdr.e_phoff + i * ehdr.e_phentsize, &phdr, sizeof(phdr))) {
            continue;
        }

        const char *type_str;
        switch (phdr.p_type) {
            case 0: type_str = "NULL"; break;
            case 1: type_str = "LOAD"; break;
            case 2: type_str = "DYNAMIC"; break;
            case 3: type_str = "INTERP"; break;
            case 4: type_str = "NOTE"; break;
            case 6: type_str = "PHDR"; break;
            case 7: type_str = "TLS"; break;
            case 0x6474e550: type_str = "GNU_EH_FRAME"; break;
            case 0x6474e551: type_str = "GNU_STACK"; break;
            case 0x6474e553: type_str = "GNU_PROPERTY"; break;
            case 0x61000010: type_str = "SCE_RELRO"; break;
            case 0x61000000: type_str = "SCE_DYNLIBDATA"; break;
            case 0x61000001: type_str = "SCE_PROCPARAM"; break;
            case 0x61000002: type_str = "SCE_MODULE_PARAM"; break;
            default: type_str = "???"; break;
        }

        char flags_str[8] = "---";
        if (phdr.p_flags & PF_R) flags_str[0] = 'R';
        if (phdr.p_flags & PF_W) flags_str[1] = 'W';
        if (phdr.p_flags & PF_X) flags_str[2] = 'X';

        LOG("  [%2d] %-16s %s vaddr=0x%010llx memsz=0x%010llx (%.1f MB)",
            i, type_str, flags_str,
            (unsigned long long)phdr.p_vaddr,
            (unsigned long long)phdr.p_memsz,
            phdr.p_memsz / (1024.0 * 1024.0));

        if (phdr.p_type == PT_LOAD) {
            if ((phdr.p_flags & (PF_R | PF_X)) == (PF_R | PF_X) && !(phdr.p_flags & PF_W)) {
                /* .text (R-X) */
                if (phdr.p_memsz > text_size) {
                    text_start = phdr.p_vaddr;
                    text_size = phdr.p_memsz;
                }
            } else if ((phdr.p_flags & PF_R) && !(phdr.p_flags & (PF_W | PF_X))) {
                /* .rodata (R--) */
                if (phdr.p_memsz > rodata_size) {
                    rodata_start = phdr.p_vaddr;
                    rodata_size = phdr.p_memsz;
                }
            } else if ((phdr.p_flags & (PF_R | PF_W)) == (PF_R | PF_W)) {
                /* .data (RW-) */
                if (phdr.p_memsz > data_size) {
                    data_start = phdr.p_vaddr;
                    data_size = phdr.p_memsz;
                }
            }
        }
    }

    LOG("\nSegments identified:");
    LOG("  .text:   0x%llx size 0x%llx (%.1f MB)", (unsigned long long)text_start, (unsigned long long)text_size, text_size / 1048576.0);
    LOG("  .rodata: 0x%llx size 0x%llx (%.1f MB)", (unsigned long long)rodata_start, (unsigned long long)rodata_size, rodata_size / 1048576.0);
    LOG("  .data:   0x%llx size 0x%llx (%.1f MB)", (unsigned long long)data_start, (unsigned long long)data_size, data_size / 1048576.0);

    /* Search .rodata for the ITEMDATABASE native hash */
    uint64_t native_hash = 0x82cbe33bd59ef411ull;
    LOG("\nSearching for ITEMDATABASE native hash 0x%llx...", (unsigned long long)native_hash);

    uint8_t *buf = malloc(CHUNK);
    if (buf && rodata_start && rodata_size) {
        int found_native = 0;
        for (uint64_t off = 0; off < rodata_size; off += CHUNK) {
            uint64_t chunk = rodata_size - off;
            if (chunk > CHUNK) chunk = CHUNK;
            if (rd(rodata_start + off, buf, chunk)) continue;
            for (size_t i = 0; i + 8 <= chunk; i += 8) {
                uint64_t v;
                memcpy(&v, buf + i, 8);
                if (v == native_hash) {
                    LOG("  FOUND at rodata+0x%llx (abs 0x%llx)",
                        (unsigned long long)(off + i),
                        (unsigned long long)(rodata_start + off + i));
                    found_native = 1;
                }
            }
        }
        if (!found_native && text_start && text_size) {
            LOG("  Not in rodata. Searching .text...");
            for (uint64_t off = 0; off < text_size; off += CHUNK) {
                uint64_t chunk = text_size - off;
                if (chunk > CHUNK) chunk = CHUNK;
                if (rd(text_start + off, buf, chunk)) continue;
                for (size_t i = 0; i + 8 <= chunk; i += 8) {
                    uint64_t v;
                    memcpy(&v, buf + i, 8);
                    if (v == native_hash) {
                        LOG("  FOUND at text+0x%llx (abs 0x%llx)",
                            (unsigned long long)(off + i),
                            (unsigned long long)(text_start + off + i));
                        found_native = 1;
                    }
                }
            }
        }
        if (!found_native && data_start && data_size) {
            LOG("  Not in text. Searching .data...");
            for (uint64_t off = 0; off < data_size; off += CHUNK) {
                uint64_t chunk = data_size - off;
                if (chunk > CHUNK) chunk = CHUNK;
                if (rd(data_start + off, buf, chunk)) continue;
                for (size_t i = 0; i + 8 <= chunk; i += 8) {
                    uint64_t v;
                    memcpy(&v, buf + i, 8);
                    if (v == native_hash) {
                        LOG("  FOUND at data+0x%llx (abs 0x%llx)",
                            (unsigned long long)(off + i),
                            (unsigned long long)(data_start + off + i));
                        found_native = 1;
                    }
                }
            }
        }
        if (!found_native) {
            LOG("  Native hash NOT FOUND in any segment");
        }
    }

    /* Also search for a few known part_ids to find the hash function */
    LOG("\nSearching for known part_ids to find hash computation...");
    uint64_t known_pids[] = {
        0x0688658c9f836075ull,  /* one of our needle part_ids */
        0x31c37a5e458b6043ull,
        0x11ca185451500003ull,
    };
    int n_pids = 3;

    if (buf && rodata_start && rodata_size) {
        for (int p = 0; p < n_pids; p++) {
            int found = 0;
            for (uint64_t off = 0; off < rodata_size; off += CHUNK) {
                uint64_t chunk = rodata_size - off;
                if (chunk > CHUNK) chunk = CHUNK;
                if (rd(rodata_start + off, buf, chunk)) continue;
                for (size_t i = 0; i + 8 <= chunk; i += 8) {
                    uint64_t v;
                    memcpy(&v, buf + i, 8);
                    if (v == known_pids[p]) {
                        LOG("  pid 0x%llx at rodata+0x%llx",
                            (unsigned long long)known_pids[p],
                            (unsigned long long)(off + i));
                        found = 1;
                    }
                }
            }
            if (!found) LOG("  pid 0x%llx NOT in rodata", (unsigned long long)known_pids[p]);
        }
    }

    free(buf);

    notify("DumpEboot: done");

done:
    if (g_log) fclose(g_log);
    return 0;
}
