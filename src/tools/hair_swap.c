// hair_swap.c — Capture and swap hair drawables at runtime.
// Reads the hair data object from the ped's Block 3 (PED+0x3D8),
// saves each unique style to /data/hair_styles.bin, and cycles
// through them on each run.
//
// Usage: deploy to PS5 while in GTA VI (player spawned in world).
//   First run:  captures current hair style as slot 0.
//   Change hair at the barber, run again: captures as slot 1, swaps to slot 0.
//   Each subsequent run cycles to the next saved style.
//   New styles are auto-detected and appended.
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

#define TITLE       "PPSA38500"
#define BASE        0x400000ull
#define RVA_PED     0xDCDBCB0u

#define STYLES_FILE "/data/hair_styles.bin"
#define LOG_FILE    "/data/hair_swap.log"
#define KILL_FILE   "/data/hair_swap.stop"
#define MAX_STYLES  32

int sceKernelGetAppInfo(int pid, void *info);
int sceKernelSendNotificationRequest(int, void *, size_t, int);

static pid_t g_pid = -1;
static uint64_t g_base = BASE;
static FILE *g_log;

static volatile int g_kern_lock;
static inline void klock(void)   { while (__sync_lock_test_and_set(&g_kern_lock, 1)) usleep(1); }
static inline void kunlock(void) { __sync_lock_release(&g_kern_lock); }

typedef struct {
    uint64_t mesh;      // data_obj + 0xF0
    uint64_t material;  // data_obj + 0xF8
    uint64_t counter;   // data_obj + 0xD8
} hair_style_t;

typedef struct {
    uint32_t count;
    uint32_t last_applied;  // index of last style we swapped TO
    hair_style_t styles[MAX_STYLES];
} style_db_t;

static void notify(const char *fmt, ...) {
    char msg[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(msg, sizeof msg, fmt, a);
    va_end(a);
    struct __attribute__((packed)) {
        int32_t f[11];
        uint8_t use_icon;
        char message[1024];
        char icon[1024];
        char pad[1027];
    } req;
    _Static_assert(sizeof(req) == 0xc30, "");
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

static void LOG(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    if (g_log) {
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fprintf(g_log, "\n");
        fflush(g_log);
    }
}

static int rd(uint64_t a, void *v, size_t n) {
    klock(); int r = kernel_proc_copyout(g_pid, (intptr_t)a, v, n); kunlock();
    return r;
}

static int wr(uint64_t a, const void *v, size_t n) {
    klock(); int r = kernel_proc_copyin(g_pid, v, (intptr_t)a, n); kunlock();
    return r;
}

static uint64_t rq(uint64_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }

static int is_ptr(uint64_t v) {
    return v >= 0x400000 && v < 0x80000000000ull && (v & 3) == 0;
}

static int title_of_pid(pid_t pid, char out[16]) {
    uint8_t info[0x100]; memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return -1;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) {
            uint8_t c = info[i + k];
            if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break;
        }
        if (k == 9) { memcpy(out, info + i, 9); out[9] = 0; return 0; }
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
        if (ki->ki_structsize <= 0) break;
        p += ki->ki_structsize;
        if (ki->ki_pid <= 0 || strncmp(ki->ki_comm, "eboot.bin", 9)) continue;
        if (!title_of_pid(ki->ki_pid, tid) && !strcmp(tid, TITLE)) { found = ki->ki_pid; break; }
    }
    free(buf); return found;
}

static int load_db(style_db_t *db) {
    memset(db, 0, sizeof *db);
    FILE *f = fopen(STYLES_FILE, "rb");
    if (!f) return 0;
    size_t n = fread(db, 1, sizeof *db, f);
    fclose(f);
    if (n < sizeof(uint32_t) * 2 || db->count > MAX_STYLES) {
        memset(db, 0, sizeof *db);
        return 0;
    }
    return 1;
}

static int save_db(const style_db_t *db) {
    FILE *f = fopen(STYLES_FILE, "wb");
    if (!f) return -1;
    fwrite(db, 1, sizeof *db, f);
    fclose(f);
    return 0;
}

static int style_eq(const hair_style_t *a, const hair_style_t *b) {
    return a->mesh == b->mesh && a->material == b->material;
}

static int find_style(const style_db_t *db, const hair_style_t *s) {
    for (uint32_t i = 0; i < db->count; i++)
        if (style_eq(&db->styles[i], s)) return (int)i;
    return -1;
}

int main(void) {
    g_log = fopen(LOG_FILE, "w");
    LOG("hair_swap starting");
    notify("Hair Swap: starting...");

    // find GTA VI
    for (int tries = 0; tries < 60; tries++) {
        if (access(KILL_FILE, F_OK) == 0) { LOG("killed"); notify("Hair Swap: stopped."); goto done; }
        g_pid = find_gta();
        if (g_pid >= 0) break;
        LOG("GTA VI not running, retry %d...", tries);
        if (tries == 0) notify("Hair Swap: waiting for GTA VI...");
        sleep(5);
    }
    if (g_pid < 0) { LOG("GTA VI not found after 5 min"); notify("Hair Swap: game not found!"); goto done; }
    LOG("GTA VI pid %d", (int)g_pid);

    // wait for ped
    uint64_t ped = 0;
    for (int wait = 0; wait < 60; wait++) {
        if (access(KILL_FILE, F_OK) == 0) { LOG("killed"); notify("Hair Swap: stopped."); goto done; }
        ped = rq(g_base + RVA_PED);
        if (ped && is_ptr(ped)) break;
        if (wait == 0) notify("Hair Swap: waiting for player...");
        ped = 0;
        sleep(2);
    }
    if (!ped || !is_ptr(ped)) { LOG("ped invalid"); notify("Hair Swap: ped not found!"); goto done; }
    LOG("ped @ 0x%llx", (unsigned long long)ped);

    // read Block 3 data object pointer (PED+0x3D8)
    uint64_t data_obj = rq(ped + 0x3D8);
    if (!data_obj || !is_ptr(data_obj)) {
        LOG("Block 3 data obj invalid: 0x%llx", (unsigned long long)data_obj);
        notify("Hair Swap: data obj invalid!");
        goto done;
    }
    LOG("hair data obj @ 0x%llx", (unsigned long long)data_obj);

    // read current hair style
    hair_style_t current;
    if (rd(data_obj + 0xF0, &current.mesh, 8) ||
        rd(data_obj + 0xF8, &current.material, 8) ||
        rd(data_obj + 0xD8, &current.counter, 8)) {
        LOG("failed to read hair pointers");
        notify("Hair Swap: read failed!");
        goto done;
    }

    LOG("current hair: mesh=0x%llx material=0x%llx counter=0x%llx",
        (unsigned long long)current.mesh,
        (unsigned long long)current.material,
        (unsigned long long)current.counter);

    if (!is_ptr(current.mesh) || !is_ptr(current.material)) {
        LOG("hair pointers don't look valid");
        notify("Hair Swap: bad pointers!");
        goto done;
    }

    // load style database
    style_db_t db;
    load_db(&db);
    LOG("loaded %u saved styles", db.count);

    // check if current style is already known
    int cur_idx = find_style(&db, &current);
    if (cur_idx < 0) {
        // new style discovered
        if (db.count >= MAX_STYLES) {
            LOG("style DB full (%d)", MAX_STYLES);
            notify("Hair Swap: DB full!");
            goto done;
        }
        cur_idx = (int)db.count;
        db.styles[db.count] = current;
        db.count++;
        LOG("saved new style as slot %d", cur_idx);
        notify("Hair Swap: captured style #%d (mesh=%llx)",
               cur_idx, (unsigned long long)current.mesh);
    } else {
        LOG("current style is slot %d", cur_idx);
    }

    if (db.count < 2) {
        // only one style known — can't swap yet
        save_db(&db);
        LOG("only 1 style known, change hair at barber and run again");
        notify("Hair Swap: 1 style saved. Change hair & run again!");
        goto done;
    }

    // pick next style to apply (cycle through)
    int next_idx = (cur_idx + 1) % (int)db.count;
    hair_style_t *target = &db.styles[next_idx];

    LOG("swapping to slot %d: mesh=0x%llx material=0x%llx",
        next_idx, (unsigned long long)target->mesh,
        (unsigned long long)target->material);

    // verify target pointers are still valid by trying to read from them
    uint8_t probe[8];
    if (rd(target->mesh, probe, 8)) {
        LOG("target mesh ptr 0x%llx is dead (freed?), removing style",
            (unsigned long long)target->mesh);
        notify("Hair Swap: style #%d expired!", next_idx);
        // remove dead style from db
        for (int i = next_idx; i < (int)db.count - 1; i++)
            db.styles[i] = db.styles[i + 1];
        db.count--;
        save_db(&db);
        goto done;
    }

    // write the new pointers
    if (wr(data_obj + 0xF0, &target->mesh, 8)) {
        LOG("failed to write mesh ptr");
        notify("Hair Swap: write failed!");
        goto done;
    }
    if (wr(data_obj + 0xF8, &target->material, 8)) {
        LOG("failed to write material ptr");
        notify("Hair Swap: write failed (material)!");
        // try to restore mesh
        wr(data_obj + 0xF0, &current.mesh, 8);
        goto done;
    }

    db.last_applied = (uint32_t)next_idx;
    save_db(&db);

    LOG("SUCCESS: swapped to style #%d", next_idx);
    notify("Hair Swap: now style #%d/%d!", next_idx, (int)db.count);

done:
    unlink(KILL_FILE);
    if (g_log) fclose(g_log);
    return 0;
}
