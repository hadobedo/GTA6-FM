#pragma once
#include <stdint.h>

#define NES_MAX_ROMS 64
#define NES_SCREEN_W 256
#define NES_SCREEN_H 240

int  nes_scan_roms(void);
int  nes_rom_count(void);
const char *nes_rom_name(int idx);
int  nes_load(int idx);
void nes_unload(void);
int  nes_active(void);
void nes_set_input(uint32_t mb_buttons);
int  nes_tick_frame(void);
void nes_draw(uint32_t *canvas, int cw, int ch);
