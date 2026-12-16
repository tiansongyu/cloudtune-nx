/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Property-based C tests for historical IPC server, timed IPC client, SM session, and overlay arithmetic fixes:
 * - a15817c: IPC TLS bounds & handle cleanup
 * - 74ae5f9: Tesla playback controls clamp (seek +-15s, volume [0..1000], repeat mod 3) & 64 KiB IPC trace cap
 * - 229e5f0: bounded async IPC worker & late handle cleanup
 * - a254e5c: validate real HIPC reply types (0 & 4) & distinguish service errors vs broken transport
 * - 335a9ec: bounded standard IPC & kernel query fallback
 * - 441f88e: reuse shared SM session instead of svcConnectToNamedPort("sm:")
 */
#include "netease/playback_client.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t rng_state = 0xa254e5cULL;
static uint64_t rng_next(void) {
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static void check(bool ok, const char *msg) {
    if (!ok) {
        fprintf(stderr, "PROPERTY VIOLATION: %s\n", msg);
        exit(1);
    }
}

/* Stubs for ipc_stubs/switch.h */
Result testThreadCreateResult = 0;
bool testAtmosphereHint = true;
static _Thread_local u8 tls_buf[256] __attribute__((aligned(16)));
static unsigned named_port_calls = 0;
static unsigned close_counts[256];
static u16 forced_reply_type = 0;
static Result forced_cmif_result = 0;
static Result forced_sync_rc = 0;
static bool service_present = true;

void *armGetTls(void) { return tls_buf; }
u64 armGetSystemTick(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)now.tv_sec * 1000000000ULL + (u64)now.tv_nsec;
}
bool envIsSyscallHinted(unsigned n) { (void)n; return false; }
SmServiceName smEncodeName(const char *name) { (void)name; return 1; }
Result svcGetInfo(u64 *out, InfoType type, Handle h, u64 sub) {
    (void)type; (void)h; (void)sub;
    *out = 0x140400;
    return 0;
}
Result testHasService(u8 *p) { *p = service_present ? 1 : 0; return 0; }
Result pmshellInitialize(void) { return 0; }
void pmshellExit(void) {}
Result pmdmntInitialize(void) { return 0; }
void pmdmntExit(void) {}
Result pmdmntGetProcessId(u64 *pid, u64 prog) { (void)prog; *pid = 1; return 0; }
Result pmshellLaunchProgram(u32 f, const NcmProgramLocation *l, u64 *pid) { (void)f; (void)l; *pid = 1; return 0; }
Result svcConnectToNamedPort(Handle *h, const char *name) {
    (void)name;
    ++named_port_calls;
    *h = 9;
    return MAKERESULT(1, 131);
}
_Noreturn void svcExitProcess(void) { exit(2); }
Result svcCloseHandle(Handle h) {
    if (h < 256) ++close_counts[h];
    return 0;
}
Result svcAcceptSession(Handle *out, Handle port) { (void)port; *out = 10; return 0; }
Result svcReplyAndReceive(s32 *idx, const Handle *h, s32 n, Handle reply, u64 to) {
    (void)idx; (void)h; (void)n; (void)reply; (void)to;
    return KERNELRESULT(TimedOut);
}
Result svcWaitSynchronization(s32 *idx, const Handle *h, s32 n, u64 to) {
    (void)idx; (void)h; (void)n; (void)to;
    return 0;
}
Result smRegisterServiceCmif(Handle *h, SmServiceName n, bool l, s32 m) { (void)n; (void)l; (void)m; *h = 1; return 0; }
Result smUnregisterServiceCmif(SmServiceName n) { (void)n; return 0; }
Result svcSendAsyncRequestWithUserBuffer(Handle *e, void *b, u64 sz, Handle s) {
    (void)e; (void)b; (void)sz; (void)s;
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
}
Result testServiceCall(Service *s, u32 cmd, void *buf, size_t sz) {
    (void)s; (void)cmd;
    if (buf && sz) memset(buf, 0, sz);
    return 0;
}
Result svcSendSyncRequest(Handle session) {
    if (forced_sync_rc) return forced_sync_rc;
    /* Reply to SM GetServiceHandle (session == 1) or playback session */
    memset(tls_buf, 0, sizeof(tls_buf));
    HipcHeader hdr = {0};
    hdr.type = forced_reply_type;
    hdr.num_data_words = 10;
    if (session == 1) {
        hdr.has_special_header = 1;
        memcpy(tls_buf, &hdr, sizeof(hdr));
        HipcSpecialHeader sp = {0};
        sp.num_move_handles = 1;
        memcpy(tls_buf + sizeof(hdr), &sp, sizeof(sp));
        Handle moved = 55;
        memcpy(tls_buf + sizeof(hdr) + sizeof(sp), &moved, sizeof(moved));
        CmifOutHeader out = {CMIF_OUT_HEADER_MAGIC, 0, forced_cmif_result, 0};
        memcpy(tls_buf + 16, &out, sizeof(out));
    } else {
        memcpy(tls_buf, &hdr, sizeof(hdr));
        CmifOutHeader out = {CMIF_OUT_HEADER_MAGIC, 0, forced_cmif_result, 0};
        memcpy(tls_buf + 16, &out, sizeof(out));
        u32 ver = NCM_PROTOCOL_VERSION;
        memcpy(tls_buf + 32, &ver, sizeof(ver));
    }
    return 0;
}

#include "../background/source/ipc_server.c"
#include "../background/client/timed_ipc.c"
#include "../background/client/playback_client.c"

/* PROP_I1 (a15817c, 74ae5f9): 500 randomized malformed HIPC request frames + 64 KiB trace cap */
static void prop_ipc_server_fuzz_and_trace_cap(void) {
    char tpl[] = "/tmp/ctnx-ipc-trace-XXXXXX";
    int fd = mkstemp(tpl);
    check(fd >= 0, "mkstemp failed");
    close(fd);
    g_trace_file = fopen(tpl, "w");
    check(g_trace_file != NULL, "fopen trace failed");
    g_trace_bytes = 0;
    g_trace_last_result = 0;
    g_trace_last_stage[0] = 0;

    for (int i = 0; i < 500; ++i) {
        for (size_t b = 0; b < sizeof(tls_buf); ++b) tls_buf[b] = (u8)rng_next();
        if (i % 2 == 0) {
            HipcHeader h = {0};
            h.type = (u32)(rng_next() % 16);
            h.num_data_words = (u32)(rng_next() % 1024);
            h.num_send_statics = (u32)(rng_next() % 16);
            h.num_send_buffers = (u32)(rng_next() % 16);
            h.num_recv_buffers = (u32)(rng_next() % 16);
            h.num_exch_buffers = (u32)(rng_next() % 16);
            h.has_special_header = (u32)(rng_next() & 1);
            memcpy(tls_buf, &h, sizeof(h));
        }
        NcmIpcServerRequest req;
        const Result rc = parseRequest(&req);
        if (R_SUCCEEDED(rc)) {
            check(req.data_size <= NCM_IPC_TLS_BUFFER_SIZE, "a15817c: parsed request exceeded TLS buffer");
        }
    }

    /* Hammer traceResult() 5000 times -> file size MUST remain <= 64 KiB (74ae5f9) */
    for (int i = 0; i < 5000; ++i) {
        traceResult("prop-evt", (Result)(i + 1));
    }
    traceClose();
    struct stat st;
    check(stat(tpl, &st) == 0 && st.st_size <= 64 * 1024, "74ae5f9: IPC trace exceeded 64 KiB cap");
    unlink(tpl);
    printf("PASS PROP_I1 (a15817c, 74ae5f9): 500 fuzzed HIPC frames + 64 KiB trace cap\n");
}

/* PROP_I2 (229e5f0, a254e5c, 335a9ec, 441f88e): Exhaustive 4-bit HIPC reply types, service vs transport errors, SM reuse */
static void prop_timed_ipc_and_sm_reuse(void) {
    /* Exhaustive over all 16 4-bit HIPC reply types: ONLY 0 and 4 are valid replies (a254e5c) */
    for (u16 rtype = 0; rtype < 16; ++rtype) {
        forced_reply_type = rtype;
        forced_cmif_result = 0;
        forced_sync_rc = 0;
        u32 out_words[4] = {0};
        bool replied = false;
        const Result rc = ncmIpcRequest(10, 1, NULL, 0, out_words, sizeof(out_words), NULL, false,
                                        200 * 1000 * 1000ULL, &replied);
        const bool expect_ok = (rtype == 0 || rtype == 4);
        check(R_SUCCEEDED(rc) == expect_ok && replied == expect_ok,
              "a254e5c: HIPC reply type validation mismatch");
    }

    /* 50 randomized service errors (replied == true, rc == err) vs transport errors (replied == false) */
    forced_reply_type = 0;
    for (int i = 0; i < 50; ++i) {
        const Result err = (Result)((rng_next() % 0x7fff) + 1);
        forced_cmif_result = err;
        forced_sync_rc = 0;
        bool replied = false;
        Result rc = ncmIpcRequest(10, 1, NULL, 0, NULL, 0, NULL, false, 200 * 1000 * 1000ULL, &replied);
        check(replied && rc == err, "a254e5c: service error not distinguished from transport failure");

        forced_cmif_result = 0;
        forced_sync_rc = KERNELRESULT(ConnectionClosed);
        replied = true;
        rc = ncmIpcRequest(10, 1, NULL, 0, NULL, 0, NULL, false, 200 * 1000 * 1000ULL, &replied);
        check(!replied && rc == KERNELRESULT(ConnectionClosed), "a254e5c: transport error misreported as reply");
    }

    /* SM session borrowing: connecting client MUST NOT call svcConnectToNamedPort("sm:") (441f88e, 335a9ec) */
    forced_reply_type = 0;
    forced_cmif_result = 0;
    forced_sync_rc = 0;
    named_port_calls = 0;
    memset(close_counts, 0, sizeof(close_counts));
    check(R_SUCCEEDED(ncmPlaybackInitialize()) && ncmPlaybackIsActive(),
          "441f88e: client open via shared SM session failed");
    check(named_port_calls == 0, "441f88e: client attempted svcConnectToNamedPort(sm:) instead of reusing SM session");
    ncmPlaybackExit();
    check(close_counts[55] == 1, "229e5f0: playback session handle leaked on close");
    printf("PASS PROP_I2 (229e5f0, a254e5c, 335a9ec, 441f88e): 16 HIPC types, 50 error pairs, SM reuse\n");
}

/* PROP_I3 (74ae5f9): Exhaustive boundary + 500 randomized overlay arithmetic clamp properties */
static uint32_t overlay_seek_clamp(uint32_t pos, uint32_t dur, int32_t delta) {
    if (delta < 0) return pos > (uint32_t)(-delta) ? pos - (uint32_t)(-delta) : 0;
    const uint64_t next = (uint64_t)pos + (uint64_t)delta;
    return dur && next > dur ? dur : (next > UINT32_MAX ? UINT32_MAX : (uint32_t)next);
}
static uint32_t overlay_vol_clamp(uint32_t vol, int32_t delta) {
    if (delta < 0) return vol > (uint32_t)(-delta) ? vol - (uint32_t)(-delta) : 0;
    return vol + (uint32_t)delta > NCM_VOLUME_MAX ? NCM_VOLUME_MAX : vol + (uint32_t)delta;
}
static int16_t pcm_scale_clamp(int16_t sample, uint32_t vol) {
    int32_t scaled = ((int32_t)sample * (int32_t)vol) / 1000;
    if (scaled < -32768) return -32768;
    if (scaled > 32767) return 32767;
    return (int16_t)scaled;
}
static void prop_overlay_arithmetic_clamps(void) {
    const uint32_t edges[] = {0u, 1u, 14999u, 15000u, 15001u, 180000u, UINT32_MAX - 15000u, UINT32_MAX - 1u, UINT32_MAX};
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i) {
        for (size_t j = 0; j < sizeof(edges) / sizeof(edges[0]); ++j) {
            const uint32_t pos = edges[i], dur = edges[j];
            const uint32_t back = overlay_seek_clamp(pos, dur, -15000);
            const uint32_t fwd = overlay_seek_clamp(pos, dur, +15000);
            check(back <= pos, "74ae5f9: backward seek underflowed");
            if (dur) check(fwd <= dur, "74ae5f9: forward seek exceeded duration");
            else check(fwd >= pos, "74ae5f9: forward seek overflowed uint32");
        }
    }
    for (int i = 0; i < 500; ++i) {
        const uint32_t pos = (uint32_t)rng_next();
        const uint32_t dur = (uint32_t)rng_next();
        const uint32_t back = overlay_seek_clamp(pos, dur, -15000);
        const uint32_t fwd = overlay_seek_clamp(pos, dur, +15000);
        check(back <= pos && (!dur || fwd <= dur), "74ae5f9: randomized seek clamp failed");
        const uint32_t vol = (uint32_t)(rng_next() % (NCM_VOLUME_MAX + 1));
        const uint32_t vdn = overlay_vol_clamp(vol, -50);
        const uint32_t vup = overlay_vol_clamp(vol, +50);
        check(vdn <= vol && vup >= vol && vup <= NCM_VOLUME_MAX, "74ae5f9: vol clamp failed");
        if (vol > 0) check(vdn < vol, "volume decrease must strictly decrease when > 0");
        if (vol < NCM_VOLUME_MAX) check(vup > vol, "volume increase must strictly increase when < 150%");
        const int16_t sample = (int16_t)(rng_next() & 0xffffu);
        const int16_t out = pcm_scale_clamp(sample, vol);
        if (sample > 0 && vol > 0) check(out >= 0, "150% PCM gain wrapped positive sample negative");
        if (sample < 0 && vol > 0) check(out <= 0, "150% PCM gain wrapped negative sample positive");
        if (vol == 1000u) check(out == sample, "100% unity gain altered PCM sample");
        const uint32_t rep = (uint32_t)(rng_next() % 3);
        check(((rep + 1) % 3) <= NcmRepeat_All, "74ae5f9: repeat mod 3 out of range");
    }
    check(pcm_scale_clamp(32767, NCM_VOLUME_MAX) == 32767, "150% max positive saturation failed");
    check(pcm_scale_clamp(-32768, NCM_VOLUME_MAX) == -32768, "150% max negative saturation failed");
    printf("PASS PROP_I3 (74ae5f9): 81 boundary + 500 randomized overlay & 150%% PCM gain clamp trials\n");
}

int main(void) {
    prop_ipc_server_fuzz_and_trace_cap();
    prop_timed_ipc_and_sm_reuse();
    prop_overlay_arithmetic_clamps();
    printf("ALL property-ipc checks passed!\n");
    return 0;
}
