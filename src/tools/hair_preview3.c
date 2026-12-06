// hair_preview3.c — Fast preview ped monitor.
// Watches hash, drawable ptr, AND entity ptr for changes.
// Fixed logging (no va_list reuse). 20ms polling.
// Create /data/hp3.stop to terminate.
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
#define LOG_FILE     "/data/hp3.log"
#define STOP_FILE    "/data/hp3.stop"
#define ACTIVE_VT    0xa55c0b0ull
#define PREVIEW_OFF  0x10000ull

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;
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

static char logbuf[1024];
static void LOG(const char *s) {
    printf("%s\n", s);
    if (g_log) { fprintf(g_log, "%s\n", s); fflush(g_log); }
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

#define MAX_STYLES 256
typedef struct {
    uint32_t hash;
    uint64_t drw;
    uint64_t entity;
    int verts;
    int mats;
} style_t;
static style_t styles[MAX_STYLES];
static int n_styles = 0;

static int style_is_new(uint32_t h, uint64_t d) {
    for (int i = 0; i < n_styles; i++)
        if (styles[i].hash == h && styles[i].drw == d) return 0;
    return 1;
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    unlink(STOP_FILE);
    LOG("hp3: fast preview ped monitor");
    notify("HP3: waiting for barber...");

    g_pid = find_gta();
    if (g_pid < 0) { LOG("game not found"); goto done; }

    uint64_t ped = 0;
    for (int r = 0; r < 30; r++) {
        ped = rq(g_base + RVA_PED);
        if (ped && is_ptr(ped)) break;
        sleep(2);
    }
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); goto done; }
    snprintf(logbuf, sizeof logbuf, "ped=0x%llx", (unsigned long long)ped);
    LOG(logbuf);

    uint64_t pblk = ped + PREVIEW_OFF + 0x100; // preview hair slot
    snprintf(logbuf, sizeof logbuf, "preview blk=0x%llx", (unsigned long long)pblk);
    LOG(logbuf);

    // State tracking
    uint32_t prev_hash = 0;
    uint64_t prev_drw = 0;
    uint64_t prev_ent = 0;
    int prev_active = 0;
    int changes = 0;
    int iteration = 0;
    int barber_active = 0;

    // Read FULL 0x100 block each iteration for complete state
    uint8_t blk[0x100];

    while (access(STOP_FILE, F_OK) != 0) {
        iteration++;

        // Read the entire preview hair block at once
        if (rd(pblk, blk, 0x100)) {
            usleep(20000);
            continue;
        }

        uint64_t vt;
        memcpy(&vt, blk, 8);
        int active = (vt == ACTIVE_VT);

        // Check comp_id to verify it's hair
        uint8_t cid = blk[0x9C];

        if (active && cid == 0x02) {
            if (!barber_active) {
                barber_active = 1;
                LOG("*** BARBER ACTIVE ***");
                notify("Barber active!");
            }

            uint32_t hash;
            uint64_t drw, ent, data;
            memcpy(&hash, blk + 0xF8, 4);
            memcpy(&drw,  blk + 0x20, 8);
            memcpy(&ent,  blk + 0x10, 8);
            memcpy(&data, blk + 0xD8, 8);

            // Detect ANY change: hash, drawable, or entity
            if (hash != prev_hash || drw != prev_drw || ent != prev_ent || !prev_active) {
                changes++;

                int total_verts = 0;
                int mat_count = 0;
                uint32_t mat_hash = 0;
                uint8_t lod0_cnt = 0;

                if (is_ptr(drw)) {
                    rd(drw + 0xC8, &lod0_cnt, 1);
                    uint64_t lod0_ptr = rq(drw + 0xC0);
                    if (is_ptr(lod0_ptr) && lod0_cnt > 0 && lod0_cnt <= 32) {
                        uint8_t geo[0x40];
                        for (int e = 0; e < lod0_cnt && e < 8; e++) {
                            rd(lod0_ptr + e * 0x40, geo, 0x40);
                            uint16_t cv;
                            memcpy(&cv, geo + 0x0E, 2);
                            total_verts += cv;
                        }
                    }
                    uint64_t mat_arr = rq(drw + 0x1C0);
                    if (is_ptr(mat_arr)) {
                        for (int m = 0; m < 16; m++) {
                            uint64_t mp = rq(mat_arr + m * 0x20);
                            if (!is_ptr(mp)) break;
                            mat_count++;
                            if (m == 0) rd(mp + 8, &mat_hash, 4);
                        }
                    }
                }

                int is_new = style_is_new(hash, drw);
                if (is_new && n_styles < MAX_STYLES) {
                    styles[n_styles].hash = hash;
                    styles[n_styles].drw = drw;
                    styles[n_styles].entity = ent;
                    styles[n_styles].verts = total_verts;
                    styles[n_styles].mats = mat_count;
                    n_styles++;
                }

                snprintf(logbuf, sizeof logbuf,
                    "#%d %s h=0x%04x drw=0x%llx ent=0x%llx v=%d m=%d d=%s",
                    changes, is_new ? "NEW" : "dup",
                    hash, (unsigned long long)drw,
                    (unsigned long long)ent,
                    total_verts, mat_count,
                    data == 0 ? "0" : "set");
                LOG(logbuf);

                if (is_new) {
                    char nm[64];
                    snprintf(nm, sizeof nm, "Style %d: 0x%04x %dv", n_styles, hash, total_verts);
                    notify(nm);
                }

                prev_hash = hash;
                prev_drw = drw;
                prev_ent = ent;
                prev_active = 1;
            }
        } else {
            if (prev_active && barber_active) {
                snprintf(logbuf, sizeof logbuf, "-- preview off (cid=0x%02x) %d unique so far --", cid, n_styles);
                LOG(logbuf);
                prev_active = 0;
            }
            if (barber_active && !active) {
                // Check if it came back as a different comp (slot reuse)
                // Don't reset barber_active yet — give it a few iterations
            }
        }

        // Also periodically read ALL 64 slots of the preview ped to find
        // which slot has hair (it might move!)
        if (iteration % 250 == 0 && barber_active) {
            uint64_t preview_base = ped + PREVIEW_OFF;
            int hair_slots = 0;
            for (int s = 0; s < 64; s++) {
                uint64_t saddr = preview_base + (uint64_t)s * 0x100;
                uint64_t svt = rq(saddr);
                if (svt != ACTIVE_VT) continue;
                uint8_t scid;
                rd(saddr + 0x9C, &scid, 1);
                if (scid == 0x02) {
                    uint32_t sh;
                    rd(saddr + 0xF8, &sh, 4);
                    snprintf(logbuf, sizeof logbuf, "  [scan] preview slot %d: hair hash=0x%04x", s, sh);
                    LOG(logbuf);
                    hair_slots++;
                }
            }
            snprintf(logbuf, sizeof logbuf, "  [scan] %d hair slots, %d unique styles (iter %d)", hair_slots, n_styles, iteration);
            LOG(logbuf);
        }

        // Every ~10 seconds, brief status
        if (iteration % 500 == 0) {
            snprintf(logbuf, sizeof logbuf, "... iter %d, %d changes, %d unique", iteration, changes, n_styles);
            LOG(logbuf);
        }

        usleep(20000); // 20ms polling
    }

    LOG("========================================");
    snprintf(logbuf, sizeof logbuf, "CATALOG: %d unique styles", n_styles);
    LOG(logbuf);
    LOG("========================================");
    for (int i = 0; i < n_styles; i++) {
        snprintf(logbuf, sizeof logbuf, "  [%2d] hash=0x%04x drw=0x%llx verts=%d mats=%d",
            i, styles[i].hash, (unsigned long long)styles[i].drw,
            styles[i].verts, styles[i].mats);
        LOG(logbuf);
    }
    snprintf(logbuf, sizeof logbuf, "Total changes: %d", changes);
    LOG(logbuf);

    char nm[64];
    snprintf(nm, sizeof nm, "Done! %d styles", n_styles);
    notify(nm);

done:
    unlink(STOP_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
