/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "startup.h"
#include "boot.h"
#include "heap.h"
#include "netease/playback_protocol.h"
#include <stdio.h>
#include <string.h>

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 2;
void __libnx_init_time(void);

static const SocketInitConfig sockets = {
    .tcp_tx_buf_size = 0x800, .tcp_rx_buf_size = 0x1000,
    .tcp_tx_buf_max_size = 0x4000, .tcp_rx_buf_max_size = 0x8000,
    .udp_tx_buf_size = 0x2400, .udp_rx_buf_size = 16 * 1024,
    .sb_efficiency = 2, .num_bsd_sessions = 3, .bsd_service_type = BsdServiceType_User,
};
static Result startup_result;
static bool sm_ready, fs_ready, sd_ready, time_ready, sockets_ready, log_fs_ready, log_ready;
static FsFileSystem log_fs;
static FsFile log_file;
static s64 log_offset;
static char early_log[1024];
static size_t early_size;
#define LOG_DIRECTORY "/config/netease-switch"
#define LOG_PATH LOG_DIRECTORY "/background-startup.log"
#ifndef CLOUDTUNE_VERSION
#define CLOUDTUNE_VERSION "development"
#endif

void ncmStartupWrite(const char *line) {
    const size_t sz = strlen(line);
    svcOutputDebugString(line, sz);
    if (log_ready) {
        if (R_SUCCEEDED(fsFileWrite(&log_file, log_offset, line, sz, FsWriteOption_Flush))) {
            log_offset += (s64)sz; fsFileFlush(&log_file);
        }
    } else if (sz < sizeof(early_log) - early_size) {
        memcpy(early_log + early_size, line, sz + 1); early_size += sz;
    }
}
void ncmStartupRecord(const char *stage, Result rc) {
    char line[160];
    snprintf(line, sizeof(line), "%s: 0x%08lx\n", stage, (unsigned long)rc);
    ncmStartupWrite(line);
}
static void open_log(void) {
    Result rc = fsOpenSdCardFileSystem(&log_fs);
    ncmStartupRecord("log-sd-open", rc);
    if (R_FAILED(rc)) return;
    log_fs_ready = true;
    fsFsCreateDirectory(&log_fs, "/config"); fsFsCreateDirectory(&log_fs, LOG_DIRECTORY);
    fsFsDeleteFile(&log_fs, LOG_DIRECTORY "/background-ready.log");
    fsFsDeleteFile(&log_fs, LOG_DIRECTORY "/ipc.log");
    fsFsCreateFile(&log_fs, LOG_PATH, 0, 0);
    rc = fsFsOpenFile(&log_fs, LOG_PATH, FsOpenMode_Write | FsOpenMode_Append, &log_file);
    ncmStartupRecord("log-open", rc);
    if (R_FAILED(rc)) return;
    if (R_FAILED(rc = fsFileSetSize(&log_file, 0))) {
        fsFileClose(&log_file); ncmStartupRecord("log-truncate", rc); return;
    }
    log_ready = true;
    ncmStartupWrite("CloudTune NX " CLOUDTUNE_VERSION " startup\n");
    ncmStartupWrite(early_log); early_size = 0;
}
static bool initialized(const char *stage, Result rc, bool *ready) {
    ncmStartupRecord(stage, rc);
    if (R_FAILED(rc)) { startup_result = rc; return false; }
    if (ready) *ready = true;
    return true;
}
Result ncmStartupResult(void) { return startup_result; }

static void initialize_platform(void) {
    if (!initialized("sm", smInitialize(), &sm_ready)) return;
    if (!hosversionGet()) {
        if (!initialized("set:sys", setsysInitialize(), NULL)) return;
        SetSysFirmwareVersion fw = {0};
        Result rc = setsysGetFirmwareVersion(&fw);
        setsysExit();
        if (!initialized("firmware", rc, NULL)) return;
        hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
    }
    if (!initialized("fs", fsInitialize(), &fs_ready)) return;
    open_log();
    if (!initialized("heap-address", ncmHeapStartupResult(), NULL)) return;
    ncmStartupRecordResources("before-home");
    if (!initialized("boot-gate", ncmWaitForHomeMenu(), NULL)) return;
    ncmStartupRecordResources("after-home");
    if (!initialized("sd-mount", fsdevMountSdmc(), &sd_ready)) return;
    if (!initialized("time", timeInitialize(), &time_ready)) return;
    __libnx_init_time();
    ncmStartupRecordResources("before-sockets");
    ncmStartupRecord("socket-udp-tx", sockets.udp_tx_buf_size);
    ncmStartupRecord("socket-udp-rx", sockets.udp_rx_buf_size);
    ncmStartupRecord("socket-buffer-efficiency", sockets.sb_efficiency);
    initialized("sockets", socketInitialize(&sockets), &sockets_ready);
    ncmStartupRecordResources("after-sockets");
}
void __appExit(void);
void __appInit(void) {
    initialize_platform();
    if (R_FAILED(startup_result)) {
        ncmStartupRecord("startup-exit", startup_result);
        __appExit(); svcExitProcess();
    }
}
void __appExit(void) {
    if (sockets_ready) { sockets_ready = false; socketExit(); }
    if (time_ready) { time_ready = false; timeExit(); }
    if (sd_ready) { sd_ready = false; fsdevUnmountDevice("sdmc"); }
    if (log_ready) { log_ready = false; fsFileClose(&log_file); }
    if (log_fs_ready) { log_fs_ready = false; fsFsClose(&log_fs); }
    if (fs_ready) { fs_ready = false; fsExit(); }
    if (sm_ready) { sm_ready = false; smExit(); }
}
