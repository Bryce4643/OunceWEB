/*
 * downloads - the browser's side of nx2dl, the background downloader (a
 * kaiHEN plugin, nx2dl/). Downloads Chromium starts are asked about first
 * (overlay.c's question), then handed to the plugin with the site's cookies,
 * and keep going after the browser closes. See downloads.c.
 */
#ifndef GX_DOWNLOADS_H
#define GX_DOWNLOADS_H

#include <stdint.h>

/* One download, as the overlay shows it. */
struct dl_item {
	uint32_t id;
	int state;          /* Nx2dlState_* (nx2dl_proto.h) */
	int conns;
	uint32_t speed;     /* bytes a second */
	uint64_t done;
	int64_t size;       /* -1 if not known */
	char name[64];
};

/* Whether the plugin answers (nx2dl.nso in /kaihen/plugins). Tried again at
 * most once every few seconds. */
int dl_available(void);
/* The downloads, oldest first; returns how many (at most max). */
int dl_list(struct dl_item *out, int max);
/* All of them together: how many run, and their speed. */
int dl_summary(int *running, uint32_t *speed);
void dl_pause(uint32_t id);
void dl_resume(uint32_t id);
void dl_cancel(uint32_t id);   /* stops it and deletes the partial file */
void dl_remove(uint32_t id);   /* forgets a finished one; the file stays */
/* Why a download failed, for its row. */
void dl_error(uint32_t id, char *out, int size);
/* Queues url. name may be NULL (the plugin finds one), headers too
 * ("Name: value" lines). Returns 0 on success. */
int dl_add(const char *url, const char *dir, const char *name, const char *headers);

/* "12.3 MB" */
void dl_format_size(char *out, int size, uint64_t bytes);

#endif
