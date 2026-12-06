/* gpu_overlay.h — Overlay composited into MVFG's frame pipeline via fm_bridge.
 * Renders premultiplied-alpha canvas, converts to tile order, writes to
 * MVFG-allocated buffers; MVFG's md_copy_frame composites the layer. */
#pragma once
#include <stdint.h>

#define OV_MAX_ITEMS 9
#define OV_MAX_BROWSE 12
#define OV_MAX_FOLDERS 8

enum ov_tab { OV_TAB_FOLDERS = 0, OV_TAB_TRACKS, OV_TAB_SETTINGS, OV_TAB_COUNT };

struct ov_menu_item {
    char label[32];
    char value[48];
};

struct ov_folder {
    char name[32];
    char detail[48];
    int count;
    int icon;    /* 0=music, 1=folder, 2=antenna, 3=usb, 4=heart, 5=custom-radio */
    int enabled; /* 0=grayed out (e.g. USB not connected) */
};

void ov_init(uintptr_t eboot_base, int game_pid);
void ov_set_log(void (*fn)(const char *, ...));
void ov_diag(const char *msg);
void ov_set_text(const char *text);
void ov_set_visible(int vis);
void ov_deactivate(void);
void ov_set_tab(int tab);
int  ov_get_tab(void);
void ov_set_menu_data(const struct ov_menu_item *items, int count, int sel);
void ov_set_now_playing(const char *station, const char *track);
void ov_set_now_playing_time(int elapsed_s, int total_s);
void ov_set_browse(const char titles[][48], int count, int sel, int total, const char *header);
void ov_set_browse_playing(int playing_idx);
void ov_set_folders(const struct ov_folder *folders, int count, int sel);
void ov_reload_icons(void);
void ov_set_about(int open);
int  ov_get_about(void);
void ov_set_widget(int on);
int  ov_get_widget(void);
void ov_render_widget(void);
void ov_render_frame(void);

#define OV_MAX_THEMES 16
void ov_load_themes(void);
void ov_set_theme(int theme);
int ov_get_theme(void);
int ov_theme_count(void);
const char *ov_theme_name(int theme);
