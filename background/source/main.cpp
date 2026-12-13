/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../runtime.hpp"
#include "heap.h"
#include "ipc_server.h"
#include "resources.h"
#include "startup.h"
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <malloc.h>
#include <memory>
#include <switch.h>

namespace {
static_assert(sizeof(NcmPlaybackStatus) <= NCM_IPC_RESPONSE_MAX_DATA_SIZE, "Playback status exceeds CMIF inline reply");
static_assert(sizeof(NcmAirplayStatus) <= NCM_IPC_RESPONSE_MAX_DATA_SIZE, "AirPlay status exceeds CMIF inline reply");

template <typename T> Result replyStruct(const T &v, uint8_t *out, size_t *sz) {
    std::memcpy(out, &v, sizeof(v)); *sz = sizeof(v); return 0;
}

Result dispatchRequest(void *ctx, const NcmIpcServerRequest *req, uint8_t *out, size_t *sz) {
    auto *rt = static_cast<netease::playback::Runtime *>(ctx);
    const Result bad = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    const Result io = MAKERESULT(Module_Libnx, LibnxError_IoError);
    switch (req->command_id) {
    case NcmCommand_Version: return replyStruct<uint32_t>(NCM_PROTOCOL_VERSION, out, sz);
    case NcmCommand_Ping: return 0;
    case NcmCommand_Status: return replyStruct(rt->status(), out, sz);
    case NCM_COMMAND_AIRPLAY_STATUS: return replyStruct(rt->airplay_status(), out, sz);
    case NCM_COMMAND_AIRPLAY_ENABLED: {
        uint32_t on = 0;
        if (req->data_size < sizeof(on)) return bad;
        std::memcpy(&on, req->data, sizeof(on));
        if (on > 1) return bad;
        try { return rt->set_airplay_enabled(on != 0) ? 0 : io; } catch (...) { return io; }
    }
    case NCM_COMMAND_AIRPLAY_DISCONNECT:
        try { return rt->disconnect_airplay() ? 0 : MAKERESULT(Module_Libnx, LibnxError_Timeout); }
        catch (...) { return io; }
    default: break;
    }
    if (req->command_id < NcmCommand_LoadQueue || req->command_id > NcmCommand_ClearQueue) return bad;
    const auto cmd = static_cast<NcmCommand>(req->command_id);
    uint32_t arg = 0;
    const bool hasArg = cmd == NcmCommand_LoadQueue || cmd == NcmCommand_Volume ||
                        cmd == NcmCommand_Seek || cmd == NcmCommand_Repeat || cmd == NcmCommand_Shuffle;
    if (hasArg) {
        if (req->data_size < sizeof(arg)) return bad;
        std::memcpy(&arg, req->data, sizeof(arg));
    }
    return rt->command(cmd, arg) ? 0 : bad;
}
Result dispatch(void *ctx, const NcmIpcServerRequest *req, uint8_t *out, size_t *sz) noexcept {
    try { return dispatchRequest(ctx, req, out, sz); }
    catch (const std::bad_alloc &) { *sz = 0; return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory); }
    catch (...) { *sz = 0; return MAKERESULT(Module_Libnx, LibnxError_IoError); }
}
struct CurlLifetime {
    CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    ~CurlLifetime() { if (rc == CURLE_OK) curl_global_cleanup(); }
};
int run() {
    if (R_FAILED(ncmStartupResult())) return 1;
    ncmStartupRecordResources("before-runtime");
    if (!ncmCanStartWork()) { ncmStartupRecord("runtime-resource-guard", MAKERESULT(Module_Kernel, 132)); return 1; }
    CurlLifetime curl;
    ncmStartupRecord("curl", static_cast<Result>(curl.rc));
    if (curl.rc != CURLE_OK) return 1;
    auto rt = std::make_unique<netease::playback::Runtime>(netease::playback::EngineConfig{
        NCM_CONFIG_DIRECTORY, NCM_CONFIG_DIRECTORY "/cacert.pem", ncmCanStartWork, [] { malloc_trim(0); }});
    const bool started = rt->start();
    ncmStartupRecordResources("after-runtime");
    ncmStartupRecord("heap-last-result", ncmHeapLastResult());
    ncmStartupRecord("heap-committed-bytes", static_cast<Result>(ncmHeapCommittedSize()));
    ncmStartupRecord("runtime", started ? 0 : MAKERESULT(Module_Libnx, LibnxError_IoError));
    if (!started) return 1;
    NcmIpcServer server{};
    Result rc = ncmIpcServerInitialize(&server, NCM_SERVICE_NAME, 8);
    ncmStartupRecord("ipc-register", rc);
    if (R_FAILED(rc)) return 1;
    ncmStartupRecordResources("ready-resources");
    if (FILE *f = std::fopen(NCM_CONFIG_DIRECTORY "/background-ready.log", "w")) {
        std::fputs("CloudTune NX background ready; protocol 1\n", f); std::fclose(f);
    }
    ncmStartupRecord("ready", 0);
    // Keep the IPC server thread above the audio worker (49) and downloader (55)
    // so status polls and track-switch commands never starve on Switch Core 3.
    svcSetThreadPriority(CUR_THREAD_HANDLE, 44);
    for (;;) {
        Result r = ncmIpcServerProcess(&server, dispatch, rt.get());
        if (R_FAILED(r) && r != KERNELRESULT(ConnectionClosed)) svcSleepThread(10000000);
    }
}
} // namespace
int main(int, char **) {
    try { return run(); }
    catch (const std::bad_alloc &) {
        ncmStartupRecordResources("allocation-failure");
        ncmStartupRecord("heap-last-result", ncmHeapLastResult());
        ncmStartupRecord("runtime-allocation", MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    } catch (...) {
        ncmStartupRecord("runtime-exception", MAKERESULT(Module_Libnx, LibnxError_IoError));
    }
    return 1;
}
