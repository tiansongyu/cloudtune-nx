/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "timed_ipc.h"
#include <string.h>

enum { PageSize = 256, MaxInline = 192 };
static u8 page[PageSize] __attribute__((aligned(16)));
static Thread worker;
static Mutex work_mutex;
static CondVar request_ready, reply_ready;
static bool worker_started, worker_stop, close_work_session;
static enum { Idle, Pending, Done } state;
static Handle work_session;

static void ipcWorker(void *unused) {
    (void)unused;
    mutexLock(&work_mutex);
    for (;;) {
        while (!worker_stop && state != Pending) condvarWait(&request_ready, &work_mutex);
        if (worker_stop) break;
        memcpy(armGetTls(), page, PageSize);
        const Handle sess = work_session;
        mutexUnlock(&work_mutex);
        const Result rc = svcSendSyncRequest(sess);
        mutexLock(&work_mutex);
        if (close_work_session) { svcCloseHandle(sess); close_work_session = false; }
        if (R_SUCCEEDED(rc)) memcpy(page, armGetTls(), PageSize);
        else { memset(page, 0, PageSize); memcpy(page + 8, &rc, sizeof(rc)); }
        state = Done;
        condvarWakeAll(&reply_ready);
    }
    mutexUnlock(&work_mutex);
}
static Result startWorker(void) {
    if (worker_started) return 0;
    Result rc = threadCreate(&worker, ipcWorker, NULL, NULL, 0x4000, 44, -2);
    if (R_FAILED(rc)) return rc;
    worker_stop = false;
    if (R_FAILED(rc = threadStart(&worker))) { threadClose(&worker); return rc; }
    worker_started = true;
    return 0;
}
static Result protocolError(void) { return MAKERESULT(421, 1); }
static Result timeoutError(void) { return MAKERESULT(Module_Libnx, LibnxError_Timeout); }

static Result response(void *out, size_t size, Handle *moved, bool *replied) {
    const u32 *words = (const u32 *)page;
    if (!words[0] && !words[1]) return words[2] ? words[2] : protocolError();
    HipcHeader hdr; memcpy(&hdr, page, sizeof(hdr));
    HipcParsedRequest parsed = hipcParseRequest(page);
    Result rc = protocolError();
    const uintptr_t start = (uintptr_t)parsed.data.data_words, end = (uintptr_t)page + PageSize;
    const uintptr_t aligned = (start + 15) & ~(uintptr_t)15;
    const size_t bytes = (size_t)hdr.num_data_words * sizeof(u32), pad = aligned - start;
    if ((hdr.type == 0 || hdr.type == CmifCommandType_Request) &&
        !hdr.num_send_statics && !hdr.num_send_buffers && !hdr.num_recv_buffers &&
        !hdr.num_exch_buffers && !hdr.recv_static_mode && !parsed.meta.send_pid &&
        start >= (uintptr_t)page && start <= end && bytes <= end - start &&
        bytes >= pad + sizeof(CmifOutHeader)) {
        CmifOutHeader cmif; memcpy(&cmif, (void *)aligned, sizeof(cmif));
        const bool ok = R_SUCCEEDED(cmif.result);
        const u32 exp_h = ok && moved ? 1u : 0u;
        if (cmif.magic == CMIF_OUT_HEADER_MAGIC && cmif.version == 0 && !parsed.meta.num_copy_handles &&
            parsed.meta.num_move_handles == exp_h && (!ok || bytes >= pad + sizeof(cmif) + size) &&
            (!exp_h || parsed.data.move_handles[0] != INVALID_HANDLE)) {
            rc = cmif.result;
            if (ok) {
                if (size) memcpy(out, (void *)(aligned + sizeof(cmif)), size);
                if (moved) { *moved = parsed.data.move_handles[0]; parsed.data.move_handles[0] = INVALID_HANDLE; }
            }
            if (replied) *replied = true;
        }
    }
    for (u32 i = 0; i < parsed.meta.num_copy_handles; ++i)
        if (parsed.data.copy_handles[i]) svcCloseHandle(parsed.data.copy_handles[i]);
    for (u32 i = 0; i < parsed.meta.num_move_handles; ++i)
        if (parsed.data.move_handles[i]) svcCloseHandle(parsed.data.move_handles[i]);
    return rc;
}
bool ncmIpcIdle(void) {
    mutexLock(&work_mutex);
    const bool idle = state != Pending;
    if (state == Done) { response(NULL, 0, NULL, NULL); state = Idle; }
    mutexUnlock(&work_mutex);
    return idle;
}
bool ncmIpcPending(void) {
    mutexLock(&work_mutex); const bool p = state == Pending; mutexUnlock(&work_mutex); return p;
}
void ncmIpcCloseSession(Handle sess) {
    if (!sess) return;
    mutexLock(&work_mutex);
    if (state == Pending && work_session == sess) close_work_session = true;
    else svcCloseHandle(sess);
    mutexUnlock(&work_mutex);
}
Result ncmIpcRequest(Handle sess, u32 cmd, const void *in, size_t in_sz, void *out, size_t out_sz,
                     Handle *moved, bool send_pid, u64 timeout_ns, bool *replied) {
    if (replied) *replied = false;
    if (!sess || in_sz > MaxInline || out_sz > 216 || (in_sz && !in) || (out_sz && !out))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (out_sz) memset(out, 0, out_sz);
    if (moved) *moved = INVALID_HANDLE;
    if (!ncmIpcIdle()) return timeoutError();
    Result rc = startWorker();
    if (R_FAILED(rc)) return rc;
    mutexLock(&work_mutex);
    memset(page, 0, PageSize);
    CmifRequest req = cmifMakeRequest(page, (CmifRequestFormat){.request_id = cmd, .data_size = in_sz, .send_pid = send_pid});
    if (in_sz) memcpy(req.data, in, in_sz);
    work_session = sess; state = Pending;
    condvarWakeOne(&request_ready);
    const u64 started = armGetSystemTick();
    while (state == Pending) {
        const u64 el = armTicksToNs(armGetSystemTick() - started);
        if (el >= timeout_ns) { rc = timeoutError(); break; }
        rc = condvarWaitTimeout(&reply_ready, &work_mutex, timeout_ns - el);
        if (R_FAILED(rc) && rc != KERNELRESULT(Cancelled) && rc != KERNELRESULT(TimedOut)) break;
    }
    if (state == Done) { rc = response(out, out_sz, moved, replied); state = Idle; }
    mutexUnlock(&work_mutex);
    return rc;
}
void ncmIpcShutdown(void) {
    if (!ncmIpcIdle()) svcExitProcess();
    if (!worker_started) return;
    mutexLock(&work_mutex); worker_stop = true; condvarWakeOne(&request_ready); mutexUnlock(&work_mutex);
    if (R_FAILED(threadWaitForExit(&worker))) svcExitProcess();
    threadClose(&worker); worker_started = false;
}
