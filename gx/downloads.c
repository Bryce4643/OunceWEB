/*
 * downloads - the browser's side of nx2dl. A session with the plugin, opened
 * when first needed, used from the overlay (the pad's thread) and cdp.c (its
 * own): a mutex keeps them apart. On the Switch 1 there is no kaiHEN: every
 * call says there is no downloader, and Chromium downloads as before.
 */
#include "downloads.h"

#include <stdio.h>
#include <string.h>
#include <switch.h>

#ifdef __SWITCH2__
#include "nx2dl_client.h"

static Mutex lock;
static Service plugin;
static int open_ok;
static uint64_t last_try;

/* With the lock. */
static int ensure(void)
{
	uint64_t now = armGetSystemTick();

	if (open_ok)
		return 1;
	if (last_try && armTicksToNs(now - last_try) < 3000000000ULL)
		return 0;
	last_try = now;
	open_ok = R_SUCCEEDED(nx2dlOpen(&plugin));
	return open_ok;
}

/* A call failed: the plugin may have stopped. Opened again next time. */
static void dropped(Result rc)
{
	if (R_FAILED(rc) && R_VALUE(rc) != MAKERESULT(Module_Libnx, LibnxError_NotFound)) {
		serviceClose(&plugin);
		open_ok = 0;
	}
}

int dl_available(void)
{
	int ok;

	mutexLock(&lock);
	ok = ensure();
	mutexUnlock(&lock);
	return ok;
}

int dl_list(struct dl_item *out, int max)
{
	int n = 0;

	mutexLock(&lock);
	if (ensure()) {
		for (; n < max; n++) {
			Nx2dlJobInfo info;
			Result rc = nx2dlGetJob(&plugin, (uint32_t)n, &info);

			if (R_FAILED(rc)) {
				dropped(rc);
				break;
			}
			out[n].id = info.id;
			out[n].state = info.state;
			out[n].conns = info.conns;
			out[n].speed = info.speed;
			out[n].done = info.done;
			out[n].size = info.size;
			snprintf(out[n].name, sizeof(out[n].name), "%.31s", info.name);
		}
	}
	mutexUnlock(&lock);
	return n;
}

int dl_summary(int *running, uint32_t *speed)
{
	Nx2dlSummary s = { 0 };
	int ok = 0;

	mutexLock(&lock);
	if (ensure()) {
		Result rc = nx2dlGetSummary(&plugin, &s);

		ok = R_SUCCEEDED(rc);
		dropped(rc);
	}
	mutexUnlock(&lock);
	*running = (int)(s.running + s.queued);
	*speed = s.speed;
	return ok ? (int)s.job_count : -1;
}

static void job_command(uint32_t cmd, uint32_t id)
{
	mutexLock(&lock);
	if (ensure())
		dropped(nx2dlJobCommand(&plugin, cmd, id));
	mutexUnlock(&lock);
}

void dl_pause(uint32_t id) { job_command(Nx2dlCmd_Pause, id); }
void dl_resume(uint32_t id) { job_command(Nx2dlCmd_Resume, id); }
void dl_cancel(uint32_t id) { job_command(Nx2dlCmd_Cancel, id); }
void dl_remove(uint32_t id) { job_command(Nx2dlCmd_Remove, id); }

void dl_error(uint32_t id, char *out, int size)
{
	char text[64] = "";

	mutexLock(&lock);
	if (ensure())
		dropped(nx2dlGetError(&plugin, id, text));
	mutexUnlock(&lock);
	snprintf(out, size, "%s", text);
}

int dl_add(const char *url, const char *dir, const char *name, const char *headers)
{
	Result rc;

	mutexLock(&lock);
	ensure();
	/* Without the plugin the job file still waits in the inbox: it is
	 * picked up when the plugin starts. */
	rc = nx2dlAdd(open_ok ? &plugin : NULL, url, dir, name, headers);
	if (open_ok)
		dropped(rc);
	mutexUnlock(&lock);
	return R_SUCCEEDED(rc) ? 0 : -1;
}

#else /* the Switch 1: no kaiHEN, no plugin */

int dl_available(void) { return 0; }
int dl_list(struct dl_item *out, int max) { (void)out; (void)max; return 0; }
int dl_summary(int *running, uint32_t *speed) { *running = 0; *speed = 0; return -1; }
void dl_pause(uint32_t id) { (void)id; }
void dl_resume(uint32_t id) { (void)id; }
void dl_cancel(uint32_t id) { (void)id; }
void dl_remove(uint32_t id) { (void)id; }
void dl_error(uint32_t id, char *out, int size) { (void)id; if (size) out[0] = 0; }
int dl_add(const char *url, const char *dir, const char *name, const char *headers) { (void)url; (void)dir; (void)name; (void)headers; return -1; }

#endif

void dl_format_size(char *out, int size, uint64_t bytes)
{
	if (bytes >= 1000000000ULL)
		snprintf(out, size, "%.2f GB", bytes / 1e9);
	else if (bytes >= 1000000ULL)
		snprintf(out, size, "%.1f MB", bytes / 1e6);
	else if (bytes >= 1000ULL)
		snprintf(out, size, "%.0f KB", bytes / 1e3);
	else
		snprintf(out, size, "%u B", (unsigned)bytes);
}
