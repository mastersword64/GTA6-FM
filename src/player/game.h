#pragma once
#include <stdint.h>
#include <sys/types.h>

typedef void (*game_log_fn)(const char *fmt, ...);

pid_t game_find_gta(void);
int game_init(game_log_fn log);
int game_add_custom(void);
int game_wait_obj(void);
int game_install_caves(void);
void game_cleanup_caves(void);
int game_poll_custom(void);
int game_in_vehicle(void);
pid_t game_get_pid(void);
int game_alive(void);
void game_update_name(const char *title);
int game_poll_pad(void);
void game_tune_custom(void);
int game_check_readd(void);
int game_coexist_info(void);

#define GMENU_NONE    0
#define GMENU_TOGGLE  1
#define GMENU_UP      2
#define GMENU_DOWN    3
#define GMENU_LEFT    4
#define GMENU_RIGHT   5
#define GMENU_CROSS   6
#define GMENU_CIRCLE  7
#define GMENU_L1      8
#define GMENU_R1      9
#define GMENU_TRIANGLE 10
#define GMENU_SQUARE   11
#define GMENU_QUICK_PAUSE 12
void game_set_button(const char *action, const char *combo);
int game_has_bridge(void);
int game_wait_bridge(void);
uint32_t bridge_pad_read_raw(void);
uint32_t game_pad_read_direct(void);
void game_set_pad_suppress(int on);
uint32_t game_current_station_hash(void);
const char *game_station_name(uint32_t hash);
int game_station_is_custom(void);
void game_dump_stations(void);
int game_menu_poll(int menu_open);
void game_kern_lock(void);
void game_kern_unlock(void);
int  game_dmap_write(uint64_t va, void *buf, size_t len);
// station mode: The Vault on the wheel as the GTA6-FM station (returns its station object, 0 = failed)
uint64_t game_station_setup(void);
void game_tune_station(void);   // auto-tune to it (getting in a car, opening the menu)
void game_station_label(const char *text);

// wheel icon: The Vault's icon texture shows a 256x256 BC7 picture (64 KB); NULL = the game's own icon again
void game_icon_set(const uint8_t *bc7);
void game_icon_tick(void);
// wheel open on the GTA6-FM station: 1 = next (R2), -1 = previous (L2), 2 = shuffle toggle (L3), 0 = nothing. ~50 ms polls.
int game_wheel_pad(void);
// live label: the open wheel rebuilds the station label after a song change (call every ~50 ms)
void game_station_live_tick(void);
