// SPDX-License-Identifier: GPL-2.0-only
// nx2dl's download engine: the queue, the workers, resume.
#pragma once

#include <switch.h>

#include "nx2dl_proto.h"

// Starts the scheduler and the workers. `sd` stays open while it runs.
Result engineStart(FsFileSystem* sd);
// Stops everything, saving each job's state so it resumes next time.
void engineStop(void);

void engineSummary(Nx2dlSummary* out);
// index-th job in the list (oldest first); false past the end.
bool engineJob(u32 index, Nx2dlJobInfo* out);
void engineError(u32 id, char out[64]);
Result enginePause(u32 id);
Result engineResume(u32 id);
Result engineCancel(u32 id);
Result engineRemove(u32 id);
void enginePauseAll(void);
void engineResumeAll(void);
void engineScanInbox(void);

// Appends a line to sdmc:/nx2dl/log.txt.
void engineLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
