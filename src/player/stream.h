#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct vr_stream vr_stream;
int vr_is_stream(const char *path);
vr_stream *vr_stream_open(const char *url, unsigned *rate, unsigned *ch,
                           char *title_out, size_t title_sz);
long vr_stream_read(vr_stream *s, int16_t *buf, long frames);
const char *vr_stream_title(vr_stream *s);
int vr_stream_alive(vr_stream *s);
void vr_stream_close(vr_stream *s);
// GET url into a malloc'd NUL-terminated body (headers stripped). extra_hdr: "Name: v\r\n" lines or NULL.
// *status gets the HTTP status (0 on connect failure). Returns NULL on failure.
char *vr_http_get(const char *url, const char *extra_hdr, int *status, long max_bytes);
// same, binary-safe: *out_len = body length
char *vr_http_get_n(const char *url, const char *extra_hdr, int *status, long max_bytes, long *out_len);
