#pragma once
// Album art on the radio wheel icon (The Vault's texture), fetched per Jellyfin track in a background thread.
int wheel_art_start(void (*log)(const char *fmt, ...));
void wheel_art_track(const char *url);   // new track: a Jellyfin track's cover (else its album's); others: The Vault's icon
void wheel_art_stop(void);               // stop the thread, The Vault's own icon back
