#pragma once
#include <stdint.h>
#include <sys/types.h>

typedef void (*game_log_fn)(const char *fmt, ...);

pid_t game_find_gta(void);
int game_init(game_log_fn log);
int game_add_custom(void);
int game_install_caves(void);
void game_cleanup_caves(void);
int game_poll_custom(void);
int game_in_vehicle(void);
pid_t game_get_pid(void);
void game_update_name(const char *title);
int game_poll_pad(void);
void game_tune_custom(void);
int game_check_readd(void);
int game_coexist_info(void);
