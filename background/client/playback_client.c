/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "netease/playback_client.h"
#include "timed_ipc.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static Handle g_service;
static atomic_flag g_busy = ATOMIC_FLAG_INIT;
static const u64 NormalTimeout = 500000000ull;
static const u64 SwitchCommandTimeout = 1500000000ull;
static Result g_connection_result, g_trace_result;
static const char *g_connection_stage = "未连接", *g_trace_stage;
static size_t g_trace_bytes;
static bool g_trace_started;
#ifndef NCM_CLIENT_LOG_NAME
#define NCM_CLIENT_LOG_NAME "ipc-client-app.log"
#endif
#ifndef CLOUDTUNE_VERSION
#define CLOUDTUNE_VERSION "development"
#endif

static void traceClient(const char *stage, Result rc, u32 cmd) {
    if ((cmd == UINT32_MAX && g_trace_stage && !strcmp(g_trace_stage, stage) && g_trace_result == rc) ||
        g_trace_bytes >= 32768)
        return;
    char line[256];
    const int n = cmd == UINT32_MAX ? snprintf(line, sizeof(line), "%s: 0x%08X\n", stage, rc)
                                    : snprintf(line, sizeof(line), "%s command=%u: 0x%08X\n", stage, cmd, rc);
    if (n <= 0 || (size_t)n >= sizeof(line)) return;
    FILE *log = fopen(NCM_CONFIG_DIRECTORY "/" NCM_CLIENT_LOG_NAME, g_trace_started ? "a" : "w");
    if (!log) return;
    if (!g_trace_started) {
        const int c = fprintf(log, "CloudTune NX %s client\n", CLOUDTUNE_VERSION);
        if (c > 0) g_trace_bytes += (size_t)c;
        g_trace_started = true;
    }
    if ((size_t)n <= 32768 - g_trace_bytes) g_trace_bytes += fwrite(line, 1, (size_t)n, log);
    fclose(log);
    g_trace_stage = stage; g_trace_result = rc;
}
static Result busy(void) { return MAKERESULT(Module_Libnx, LibnxError_Timeout); }
static bool enter(void) { return !atomic_flag_test_and_set_explicit(&g_busy, memory_order_acquire); }
static void leave(void) { atomic_flag_clear_explicit(&g_busy, memory_order_release); }
static void closeService(void) { if (g_service) ncmIpcCloseSession(g_service); g_service = INVALID_HANDLE; }

bool ncmPlaybackEnvironmentSupported(void) {
    if (hosversionIsAtmosphere()) return true;
    u64 v = 0;
    return R_SUCCEEDED(svcGetInfo(&v, (InfoType)65000, INVALID_HANDLE, 0)) && v != 0;
}
Result ncmPlaybackInitialize(void) {
    if (!enter()) return busy();
    Result rc = 0;
    if (g_service) goto done;
    g_connection_stage = "检查环境";
    if (!ncmPlaybackEnvironmentSupported()) { rc = MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer); goto done; }
    g_connection_stage = "等待上次请求结束";
    if (!ncmIpcIdle()) { rc = busy(); goto done; }
    const SmServiceName name = smEncodeName(NCM_SERVICE_NAME);
    u8 present = 0;
    g_connection_stage = "查找服务";
    rc = tipcDispatchInOut(smGetServiceSessionTipc(), 65100, name, present);
    if (R_FAILED(rc)) goto done;
    if (!present) { rc = MAKERESULT(Module_Libnx, LibnxError_NotFound); goto done; }
    g_connection_stage = "获取后台会话";
    rc = ncmIpcRequest(smGetServiceSession()->session, 1, &name, sizeof(name), NULL, 0, &g_service, false, NormalTimeout, NULL);
    if (R_FAILED(rc)) goto done;
    u32 version = 0;
    g_connection_stage = "协议握手";
    rc = ncmIpcRequest(g_service, NcmCommand_Version, NULL, 0, &version, sizeof(version), NULL, false, NormalTimeout, NULL);
    if (R_SUCCEEDED(rc) && version != NCM_PROTOCOL_VERSION) rc = MAKERESULT(421, 1);
done:
    if (R_FAILED(rc)) closeService();
    g_connection_result = rc;
    if (R_SUCCEEDED(rc)) g_connection_stage = "已连接";
    traceClient(g_connection_stage, rc, UINT32_MAX);
    leave();
    return rc;
}
void ncmPlaybackConnectionMessage(char *out, size_t size) {
    if (!out || !size) return;
    if (!enter()) { snprintf(out, size, "后台通信忙，请稍后重试"); return; }
    const Result rc = g_connection_result; const char *stage = g_connection_stage;
    leave();
    snprintf(out, size, "%s：0x%08X", stage, rc);
    if (rc != MAKERESULT(Module_Libnx, LibnxError_NotFound)) return;
    FILE *f = fopen(NCM_CONFIG_DIRECTORY "/background-startup.log", "r");
    if (!f) return;
    char line[192]; unsigned gate = 0, exited = 0; long long free_b = -1; size_t rd = 0;
    while (rd < 64u * 1024u && fgets(line, sizeof(line), f)) {
        rd += strlen(line);
        long long u, l, a;
        if (sscanf(line, "resource memory: used=%lld limit=%lld free=%lld", &u, &l, &a) == 3 && u >= 0 && l >= u && a == l - u) free_b = a;
        sscanf(line, "boot-resource-gate: 0x%x", &gate);
        sscanf(line, "startup-exit: 0x%x", &exited);
    }
    fclose(f);
    if (gate && exited && free_b >= 0 && free_b < 12ll * 1024 * 1024)
        snprintf(out, size, "上次后台启动内存不足（剩余 %lld KiB）；请关闭不需要的常驻模块", free_b / 1024);
}
void ncmPlaybackExit(void) { if (!enter()) return; closeService(); ncmIpcIdle(); leave(); }
void ncmPlaybackShutdown(void) { ncmPlaybackExit(); ncmIpcShutdown(); }
bool ncmPlaybackIsActive(void) { if (!enter()) return false; const bool a = g_service != INVALID_HANDLE; leave(); return a; }

static Result exchange(u32 cmd, const void *in, size_t in_sz, void *out, size_t out_sz) {
    if (out && out_sz) memset(out, 0, out_sz);
    if (!enter()) return busy();
    const u64 timeout = cmd == NcmCommand_ClearQueue ? 5500000000ull
                      : (cmd == NcmCommand_LoadQueue || cmd == NcmCommand_Next ||
                         cmd == NcmCommand_Previous || cmd == NcmCommand_Stop)
                            ? SwitchCommandTimeout
                            : NormalTimeout;
    bool replied = false;
    Result rc = ncmIpcRequest(g_service, cmd, in, in_sz, out, out_sz, NULL, false, timeout, &replied);
    if (R_FAILED(rc) && !replied) closeService();
    if (R_FAILED(rc)) {
        g_connection_result = rc;
        g_connection_stage = cmd == NcmCommand_Status ? "读取后台状态" : "发送后台命令";
        traceClient(g_connection_stage, rc, UINT32_MAX);
    } else if (cmd != NcmCommand_Status && cmd != NCM_COMMAND_AIRPLAY_STATUS)
        traceClient("命令已接受", rc, cmd);
    leave();
    return rc;
}
Result ncmPlaybackGetStatus(NcmPlaybackStatus *st) {
    if (!st) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    Result rc = exchange(NcmCommand_Status, NULL, 0, st, sizeof(*st));
    if (R_FAILED(rc) || st->version != NCM_PROTOCOL_VERSION) {
        if (R_SUCCEEDED(rc) && enter()) {
            closeService(); g_connection_result = MAKERESULT(421, 1); g_connection_stage = "状态协议不兼容"; leave();
        }
        memset(st, 0, sizeof(*st));
        return R_FAILED(rc) ? rc : MAKERESULT(421, 1);
    }
    st->title[sizeof(st->title) - 1] = st->artist[sizeof(st->artist) - 1] = st->message[sizeof(st->message) - 1] = 0;
    return 0;
}
static Result simple(u32 cmd) { return exchange(cmd, NULL, 0, NULL, 0); }
static Result value(u32 cmd, uint32_t v) { return exchange(cmd, &v, sizeof(v), NULL, 0); }
Result ncmPlaybackLoadQueue(uint32_t i) { return value(NcmCommand_LoadQueue, i); }
Result ncmPlaybackPlayPause(void) { return simple(NcmCommand_PlayPause); }
Result ncmPlaybackPlay(void) { return simple(NcmCommand_Play); }
Result ncmPlaybackPause(void) { return simple(NcmCommand_Pause); }
Result ncmPlaybackNext(void) { return simple(NcmCommand_Next); }
Result ncmPlaybackPrevious(void) { return simple(NcmCommand_Previous); }
Result ncmPlaybackSetVolume(uint32_t v) { return value(NcmCommand_Volume, v); }
Result ncmPlaybackSeek(uint32_t v) { return value(NcmCommand_Seek, v); }
Result ncmPlaybackSetRepeat(NcmRepeatMode v) { return value(NcmCommand_Repeat, v); }
Result ncmPlaybackSetShuffle(bool v) { return value(NcmCommand_Shuffle, v ? 1u : 0u); }
Result ncmPlaybackStop(void) { return simple(NcmCommand_Stop); }
Result ncmPlaybackClearQueue(void) { return simple(NcmCommand_ClearQueue); }
Result ncmAirplayGetStatus(NcmAirplayStatus *st) {
    if (!st) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    Result rc = exchange(NCM_COMMAND_AIRPLAY_STATUS, NULL, 0, st, sizeof(*st));
    if (R_FAILED(rc) || st->version != NCM_AIRPLAY_VERSION) {
        memset(st, 0, sizeof(*st)); return R_FAILED(rc) ? rc : MAKERESULT(421, 1);
    }
    st->name[sizeof(st->name) - 1] = st->address[sizeof(st->address) - 1] = st->title[sizeof(st->title) - 1] =
        st->artist[sizeof(st->artist) - 1] = st->message[sizeof(st->message) - 1] = 0;
    return 0;
}
Result ncmAirplaySetEnabled(bool on) { return value(NCM_COMMAND_AIRPLAY_ENABLED, on ? 1u : 0u); }
Result ncmAirplayDisconnect(void) { return simple(NCM_COMMAND_AIRPLAY_DISCONNECT); }
Result ncmPlaybackLaunchBackground(void) {
    if (!ncmPlaybackEnvironmentSupported()) return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    u64 pid = 0;
    Result rc = ncmPlaybackGetBackgroundProcessId(&pid);
    if (R_SUCCEEDED(rc) || rc != MAKERESULT(15, 1)) return rc;
    if (R_FAILED(rc = pmshellInitialize())) return rc;
    const NcmProgramLocation loc = {.program_id = NCM_PROGRAM_ID, .storageID = NcmStorageId_None};
    rc = pmshellLaunchProgram(0, &loc, &pid);
    pmshellExit();
    return R_FAILED(rc) && R_SUCCEEDED(ncmPlaybackGetBackgroundProcessId(&pid)) ? 0 : rc;
}
Result ncmPlaybackGetBackgroundProcessId(u64 *pid) {
    if (!pid) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *pid = 0;
    if (ncmIpcPending()) return busy();
    if (!ncmPlaybackEnvironmentSupported()) return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    Result rc = pmdmntInitialize();
    if (R_FAILED(rc)) return rc;
    rc = pmdmntGetProcessId(pid, NCM_PROGRAM_ID);
    pmdmntExit();
    return R_SUCCEEDED(rc) && !*pid ? MAKERESULT(Module_Libnx, LibnxError_BadInput) : rc;
}
