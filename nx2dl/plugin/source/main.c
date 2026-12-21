// SPDX-License-Identifier: GPL-2.0-only
// nx2dl: a kaiHEN plugin that downloads in the background, with the browser
// closed or a game running. Install as /kaihen/plugins/nx2dl.nso.
// Protocol: ../../common/nx2dl_proto.h.
#include <string.h>
#include <switch.h>
#include <kaihen/plugin.h>

#include "engine.h"
#include "nx2dl_proto.h"

u32 __nx_applet_type = AppletType_None;
// Sockets' transfer memory (about 5 MiB), 8 workers with two 256 KiB buffers
// each, stacks.
size_t __nx_heap_size = 0x1400000;
// Workers write to the SD card at the same time.
u32 __nx_fs_num_sessions = 6;

void __appInit(void) {}
void __appExit(void) {}

static Handle g_exit_write = INVALID_HANDLE;

static u32 inputId(const void* in, size_t in_size) {
    u32 id = 0;
    if (in_size >= sizeof(id)) memcpy(&id, in, sizeof(id));
    return id;
}

static Result command(u32 cmd, const void* in, size_t in_size, void* out, size_t* out_size,
                      void* context) {
    (void)context;
    *out_size = 0;
    switch (cmd) {
    case Nx2dlCmd_GetVersion: {
        u32 v = NX2DL_VERSION;
        memcpy(out, &v, sizeof(v));
        *out_size = sizeof(v);
        return 0;
    }
    case Nx2dlCmd_GetSummary: {
        Nx2dlSummary s;
        engineSummary(&s);
        memcpy(out, &s, sizeof(s));
        *out_size = sizeof(s);
        return 0;
    }
    case Nx2dlCmd_GetJob: {
        Nx2dlJobInfo info;
        if (!engineJob(inputId(in, in_size), &info)) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
        memcpy(out, &info, sizeof(info));
        *out_size = sizeof(info);
        return 0;
    }
    case Nx2dlCmd_GetError: {
        char text[64];
        engineError(inputId(in, in_size), text);
        memcpy(out, text, sizeof(text));
        *out_size = sizeof(text);
        return 0;
    }
    case Nx2dlCmd_Pause: return enginePause(inputId(in, in_size));
    case Nx2dlCmd_Resume: return engineResume(inputId(in, in_size));
    case Nx2dlCmd_Cancel: return engineCancel(inputId(in, in_size));
    case Nx2dlCmd_Remove: return engineRemove(inputId(in, in_size));
    case Nx2dlCmd_PauseAll: enginePauseAll(); return 0;
    case Nx2dlCmd_ResumeAll: engineResumeAll(); return 0;
    case Nx2dlCmd_ScanInbox: engineScanInbox(); return 0;
    }
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
}

int main(void) {
    Handle ready = INVALID_HANDLE, control = INVALID_HANDLE;
    Result rc = pluginRuntimeInitializeWithService(&ready, &control);
    if (R_FAILED(rc)) return rc;

    FsFileSystem sd;
    Result fs_rc = fsInitialize();
    if (R_SUCCEEDED(fs_rc)) fs_rc = fsOpenSdCardFileSystem(&sd);

    Result nifm_rc = nifmInitialize(NifmServiceType_System);
    if (R_FAILED(nifm_rc)) nifm_rc = nifmInitialize(NifmServiceType_User);

    SocketInitConfig sockets = *socketGetDefaultInitConfig();
    sockets.tcp_rx_buf_size = 0x40000;
    sockets.tcp_rx_buf_max_size = 0x100000;
    sockets.sb_efficiency = 2;
    sockets.num_bsd_sessions = 9;
    Result socket_rc = socketInitialize(&sockets);
    Result ssl_rc = sslInitialize(4);  // the most libnx allows

    Result engine_rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    if (R_SUCCEEDED(fs_rc)) {
        engine_rc = engineStart(&sd);
        engineLog("init: fs %08x nifm %08x socket %08x ssl %08x engine %08x", fs_rc, nifm_rc,
                  socket_rc, ssl_rc, engine_rc);
    }

    Handle exit_read = INVALID_HANDLE;
    PluginService service = {0};
    rc = svcCreateEvent(&g_exit_write, &exit_read);
    if (R_SUCCEEDED(rc)) rc = pluginServiceStart(&service, control, command, NULL);
    if (R_SUCCEEDED(rc)) rc = svcSignalEvent(ready);
    if (R_SUCCEEDED(rc)) svcWaitSynchronizationSingle(exit_read, UINT64_MAX);

    if (R_SUCCEEDED(engine_rc)) engineStop();
    if (service.started) pluginServiceStop(&service);
    if (exit_read != INVALID_HANDLE) svcCloseHandle(exit_read);
    if (g_exit_write != INVALID_HANDLE) svcCloseHandle(g_exit_write);
    if (R_SUCCEEDED(ssl_rc)) sslExit();
    if (R_SUCCEEDED(socket_rc)) socketExit();
    if (R_SUCCEEDED(nifm_rc)) nifmExit();
    if (R_SUCCEEDED(fs_rc)) {
        fsFsClose(&sd);
        fsExit();
    }
    pluginRuntimeExit();
    return rc;
}
