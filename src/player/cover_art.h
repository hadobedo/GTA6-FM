#pragma once
#include <stdint.h>

#define COVER_SZ 96

void cover_init(void);
int  cover_load_for_track(const char *track_path);
int  cover_load_for_track_name(const char *artist, const char *title);
int  cover_load_for_station(const char *station_name);
void cover_clear(void);
int  cover_ready(void);
const uint32_t *cover_pixels(void);
void cover_request_fetch(void);

int  cover_load_thumb(int slot, const char *path, const char *artist, const char *title);
void cover_clear_thumbs(void);
int  cover_thumb_ready(int slot);
const uint32_t *cover_thumb_pixels(int slot);
int  cover_thumb_sz(void);
