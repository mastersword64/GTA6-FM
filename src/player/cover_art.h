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

/* remote covers (Jellyfin): is_remote(path) says if get() can fetch path's cover; get() returns a malloc'd image of
 * about px x px. Fetched in a thread; thumbnails and the now-playing cover fill in when they arrive. */
void cover_set_remote(int (*is_remote)(const char *path), char *(*get)(const char *path, int px, long *len));
int  cover_load_remote(const char *path);   /* now-playing cover of a remote track; 0 = path isn't remote */

int  cover_load_thumb(int slot, const char *path, const char *artist, const char *title);
void cover_clear_thumbs(void);
int  cover_thumb_ready(int slot);
const uint32_t *cover_thumb_pixels(int slot);
int  cover_thumb_sz(void);
