// SPDX-License-Identifier: ISC
// Client side of the nx2dl plugin, for the browser and the overlay.
// Needs libnx/libounce, libkaihen's kaihen.h and, for nx2dlAdd, an "sdmc:"
// device (fsdevMountSdmc, which libnx apps have by default).
#pragma once

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>
#include <kaihen.h>

#include "nx2dl_proto.h"

// Opens the plugin's service. Close it with serviceClose().
static inline Result nx2dlOpen(Service* out) {
    Service ro = {0}, hen = {0};
    Result rc = kaihenGetRoSession(&ro);
    if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, &hen);
    HenPluginName name = {0};
    memcpy(name.name, NX2DL_PLUGIN_NAME, sizeof(NX2DL_PLUGIN_NAME));
    if (R_SUCCEEDED(rc)) rc = henOpenPlugin(&hen, &name, out);
    if (serviceIsActive(&hen)) serviceClose(&hen);
    return rc;
}

static inline Result nx2dlGetSummary(Service* s, Nx2dlSummary* out) {
    return serviceDispatchOut(s, Nx2dlCmd_GetSummary, *out);
}

static inline Result nx2dlGetJob(Service* s, uint32_t index, Nx2dlJobInfo* out) {
    return serviceDispatchInOut(s, Nx2dlCmd_GetJob, index, *out);
}

static inline Result nx2dlJobCommand(Service* s, uint32_t cmd, uint32_t id) {
    return serviceDispatchIn(s, cmd, id);
}

static inline Result nx2dlGetError(Service* s, uint32_t id, char out[64]) {
    struct {
        char text[64];
    } reply = {{0}};
    Result rc = serviceDispatchInOut(s, Nx2dlCmd_GetError, id, reply);
    memcpy(out, reply.text, 64);
    out[63] = 0;
    return rc;
}

// Queues a download. `name` and `headers` may be NULL; headers are
// "Name: value" lines separated by '\n' (cookies, referer, user agent).
// `dir` is an SD path such as "/switch/ounceweb/Downloads" (NULL: the
// plugin's default). Writes the job file, then asks the plugin to look.
static inline Result nx2dlAdd(Service* s, const char* url, const char* dir, const char* name,
                              const char* headers) {
    char path[128];
    u64 tick = armGetSystemTick();
    mkdir("sdmc:" NX2DL_DIR, 0777);
    mkdir("sdmc:" NX2DL_INBOX, 0777);
    snprintf(path, sizeof(path), "sdmc:" NX2DL_INBOX "/%016llx.tmp", (unsigned long long)tick);
    FILE* f = fopen(path, "w");
    if (!f) return MAKERESULT(Module_Libnx, LibnxError_IoError);
    fprintf(f, "url=%s\n", url);
    if (dir) fprintf(f, "dir=%s\n", dir);
    if (name) fprintf(f, "name=%s\n", name);
    if (headers) {
        const char* p = headers;
        while (*p) {
            size_t n = strcspn(p, "\r\n");
            if (n) fprintf(f, "header=%.*s\n", (int)n, p);
            p += n;
            while (*p == '\r' || *p == '\n') p++;
        }
    }
    fclose(f);
    // Renamed when complete, so the plugin never reads half a file.
    char done[128];
    snprintf(done, sizeof(done), "sdmc:" NX2DL_INBOX "/%016llx.job", (unsigned long long)tick);
    if (rename(path, done) != 0) return MAKERESULT(Module_Libnx, LibnxError_IoError);
    return s && serviceIsActive(s) ? serviceDispatch(s, Nx2dlCmd_ScanInbox) : 0;
}
