// SPDX-License-Identifier: ISC
// The nx2dl plugin's service: kaiHEN plugin IPC, 64 bytes in and out per call.
// Open it with henOpenPlugin(name "nx2dl"). New downloads are not sent over
// IPC: a client writes a job file into NX2DL_INBOX and sends ScanInbox
// (nx2dl_client.h does both).
#pragma once

#include <stdint.h>

#define NX2DL_PLUGIN_NAME "nx2dl"
#define NX2DL_VERSION 1

#define NX2DL_DIR "/nx2dl"
#define NX2DL_INBOX NX2DL_DIR "/inbox"
#define NX2DL_JOBS NX2DL_DIR "/jobs"
#define NX2DL_CONFIG NX2DL_DIR "/config.ini"
#define NX2DL_LOG NX2DL_DIR "/log.txt"
#define NX2DL_DEFAULT_DIR "/switch/ounceweb/Downloads"

enum Nx2dlCmd {
    Nx2dlCmd_GetVersion = 0,  // -> u32
    Nx2dlCmd_GetSummary = 1,  // -> Nx2dlSummary
    Nx2dlCmd_GetJob = 2,      // u32 index -> Nx2dlJobInfo
    Nx2dlCmd_Pause = 3,       // u32 id
    Nx2dlCmd_Resume = 4,      // u32 id (also retries a failed job)
    Nx2dlCmd_Cancel = 5,      // u32 id: stops it and deletes the partial file
    Nx2dlCmd_Remove = 6,      // u32 id: forgets a finished/failed/paused job, keeps its file
    Nx2dlCmd_ScanInbox = 7,   // picks up new job files now
    Nx2dlCmd_GetError = 8,    // u32 id -> char[64], why a job failed
    Nx2dlCmd_PauseAll = 9,
    Nx2dlCmd_ResumeAll = 10,
};

enum Nx2dlState {
    Nx2dlState_Queued = 0,
    Nx2dlState_Starting = 1,  // finding the size and the name
    Nx2dlState_Running = 2,
    Nx2dlState_Paused = 3,
    Nx2dlState_Done = 4,
    Nx2dlState_Failed = 5,
};

typedef struct {
    uint32_t job_count;
    uint32_t running;     // jobs downloading now
    uint32_t queued;      // jobs waiting
    uint32_t speed;       // bytes per second, all jobs
    uint64_t done;        // bytes of the unfinished jobs so far
    int64_t total;        // their sizes (-1 if one is unknown)
    uint32_t version;
    uint32_t reserved;
} Nx2dlSummary;  // 40 bytes

typedef struct {
    uint32_t id;
    uint8_t state;        // Nx2dlState
    uint8_t conns;        // connections in use
    uint16_t flags;
    uint32_t speed;       // bytes per second
    uint32_t reserved;
    uint64_t done;
    int64_t size;         // -1 if unknown
    char name[32];        // the file's name, cut to fit
} Nx2dlJobInfo;  // 64 bytes

_Static_assert(sizeof(Nx2dlSummary) <= 64, "summary fits one reply");
_Static_assert(sizeof(Nx2dlJobInfo) == 64, "job info fits one reply");
