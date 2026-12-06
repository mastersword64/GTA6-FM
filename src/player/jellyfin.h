#pragma once
// Jellyfin music source (/data/gta6-fm/jellyfin.txt).
// 1 if url + api_key are filled in (writes a template on first run).
int jf_configured(void);
// Appends "Artist - Title=http://..." entries to tracks. Returns the number added, 0 if not configured, -1 on error.
int jf_load(void (*log)(const char *fmt, ...), char **tracks, int *nt, int max);
// 1 if url is a Jellyfin track stream from jf_load.
int jf_is_track(const char *url);
// The track's cover, else its album's, as a px x px JPEG (malloc'd; NULL if none). url: a stream url or a
// "Name=url" entry. Blocking HTTP.
char *jf_image(const char *url, int px, long *len);
