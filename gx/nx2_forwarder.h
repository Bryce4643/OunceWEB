/*
 * NX2: a website's tile for hbmenu. See nx2_forwarder.c.
 */
#ifndef NX2_FORWARDER_H
#define NX2_FORWARDER_H

#include <stddef.h>
#include <stdint.h>

/* Writes sdmc:/switch/<name>.nro, which opens url in OunceWEB as flags say (F
 * full screen, T YouTube's TV version; gx/forwarder/main.c), with jpeg (256 x 256) as its icon. Returns 1 if it did; message says
 * what came of it, either way, in lines for the overlay. */
int nx2_forwarder_write(const char *url, const char *name, const uint8_t *jpeg, size_t jpeg_len, const char *flags,
			char *message, size_t room);
size_t nx2_base64_decode(const char *in, uint8_t *out, size_t room);

#endif
