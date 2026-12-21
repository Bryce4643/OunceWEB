/*
 * NX2: an extension's .crx (or .zip) unpacked into a folder. See nx2_crx.c.
 */
#ifndef NX2_CRX_H
#define NX2_CRX_H

#include <stdint.h>

/* Returns the number of files written to out_dir, or -1. */
int nx2_crx_unpack(const char *crx_path, const char *out_dir);

#endif
