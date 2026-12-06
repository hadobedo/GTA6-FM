#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "nes_player.h"
#include "agnes.h"

#define NES_ROM_DIR "/data/gta6-fm/roms"

/* MB_ button bits from fm_bridge.h / game.c */
#define MB_UP    0x10u
#define MB_RIGHT 0x20u
#define MB_DOWN  0x40u
#define MB_LEFT  0x80u
#define MB_L1    0x400u
#define MB_R1    0x800u
#define MB_TRI   0x1000u
#define MB_CIRC  0x2000u
#define MB_CROSS 0x4000u
#define MB_SQR   0x8000u

static char  *g_rom_paths[NES_MAX_ROMS];
static char   g_rom_names[NES_MAX_ROMS][48];
static int    g_rom_count;
static agnes_t *g_agnes;
static uint8_t *g_rom_data;
static size_t   g_rom_size;
static agnes_input_t g_input;

int nes_scan_roms(void) {
    for (int i = 0; i < g_rom_count; i++) { free(g_rom_paths[i]); g_rom_paths[i] = NULL; }
    g_rom_count = 0;

    DIR *d = opendir(NES_ROM_DIR);
    if (!d) {
        mkdir(NES_ROM_DIR, 0777);
        return 0;
    }
    struct dirent *e;
    while ((e = readdir(d)) && g_rom_count < NES_MAX_ROMS) {
        const char *name = e->d_name;
        size_t len = strlen(name);
        if (len < 5) continue;
        if (strcasecmp(name + len - 4, ".nes")) continue;

        char path[512];
        snprintf(path, sizeof path, "%s/%s", NES_ROM_DIR, name);
        g_rom_paths[g_rom_count] = strdup(path);

        size_t nlen = len - 4;
        if (nlen > 47) nlen = 47;
        memcpy(g_rom_names[g_rom_count], name, nlen);
        g_rom_names[g_rom_count][nlen] = 0;
        g_rom_count++;
    }
    closedir(d);
    return g_rom_count;
}

int nes_rom_count(void) { return g_rom_count; }

const char *nes_rom_name(int idx) {
    return (idx >= 0 && idx < g_rom_count) ? g_rom_names[idx] : "";
}

int nes_load(int idx) {
    if (idx < 0 || idx >= g_rom_count) return -1;
    nes_unload();

    FILE *f = fopen(g_rom_paths[idx], "rb");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    g_rom_size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);

    if (g_rom_size > 2u * 1024 * 1024) { fclose(f); return -1; }

    g_rom_data = malloc(g_rom_size);
    if (!g_rom_data) { fclose(f); return -1; }

    if (fread(g_rom_data, 1, g_rom_size, f) != g_rom_size) {
        free(g_rom_data); g_rom_data = NULL;
        fclose(f); return -1;
    }
    fclose(f);

    g_agnes = agnes_make();
    if (!g_agnes) { free(g_rom_data); g_rom_data = NULL; return -1; }

    if (!agnes_load_ines_data(g_agnes, g_rom_data, g_rom_size)) {
        agnes_destroy(g_agnes); g_agnes = NULL;
        free(g_rom_data); g_rom_data = NULL;
        return -1;
    }
    memset(&g_input, 0, sizeof g_input);
    return 0;
}

void nes_unload(void) {
    if (g_agnes)   { agnes_destroy(g_agnes); g_agnes = NULL; }
    if (g_rom_data){ free(g_rom_data); g_rom_data = NULL; }
    g_rom_size = 0;
}

int nes_active(void) { return g_agnes != NULL; }

void nes_set_input(uint32_t mb) {
    g_input.up     = !!(mb & MB_UP);
    g_input.right  = !!(mb & MB_RIGHT);
    g_input.down   = !!(mb & MB_DOWN);
    g_input.left   = !!(mb & MB_LEFT);
    g_input.a      = !!(mb & MB_CROSS);   /* Cross = A  */
    g_input.b      = !!(mb & MB_CIRC);    /* Circle = B */
    g_input.select = !!(mb & MB_SQR);     /* Square = Select */
    g_input.start  = !!(mb & MB_TRI);     /* Triangle = Start */
}

int nes_tick_frame(void) {
    if (!g_agnes) return -1;
    agnes_set_input(g_agnes, &g_input, NULL);
    return agnes_next_frame(g_agnes) ? 0 : -1;
}

void nes_draw(uint32_t *canvas, int cw, int ch) {
    if (!g_agnes) return;

    int scale = cw / NES_SCREEN_W;        /* 512/256 = 2 */
    if (scale < 1) scale = 1;
    int nw = NES_SCREEN_W * scale;
    int nh = NES_SCREEN_H * scale;
    int x_off = (cw - nw) / 2;
    int y_off = (ch - nh) / 2;
    if (x_off < 0) x_off = 0;
    if (y_off < 0) y_off = 0;

    for (int ny = 0; ny < NES_SCREEN_H; ny++) {
        int dy = y_off + ny * scale;
        if (dy >= ch) break;
        for (int nx = 0; nx < NES_SCREEN_W; nx++) {
            agnes_color_t c = agnes_get_screen_pixel(g_agnes, nx, ny);
            uint32_t px = (uint32_t)c.r
                        | ((uint32_t)c.g << 8)
                        | ((uint32_t)c.b << 16)
                        | 0xFF000000u;

            int dx = x_off + nx * scale;
            if (dx + scale > cw) continue;
            for (int sy = 0; sy < scale && dy + sy < ch; sy++)
                for (int sx = 0; sx < scale; sx++)
                    canvas[(dy + sy) * cw + dx + sx] = px;
        }
    }
}
