// SPDX-License-Identifier: ISC
// Based on switchbrew/nx-hbloader v2.4.5, adapted as a dedicated CloudTune NX
// Home Menu NRO forwarder with RomFS target configuration, clean exit to Home
// Menu, seamless OTA hot-relaunch via envSetNextLoad, and .bak recovery.
#include <switch.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_NRO "sdmc:/switch/CloudTune/CloudTune.nro"
#define DEFAULT_ARGV "\"sdmc:/switch/CloudTune/CloudTune.nro\""

const char g_noticeText[] =
    "CloudTune NX Forwarder (nx-hbloader " VERSION ")\0"
    "Dedicated NRO forwarder with OTA hot-relaunch and backup fallback.";

static char g_defaultNroPath[512] = DEFAULT_NRO;
static char g_defaultArgv[2048] = DEFAULT_ARGV;
static char g_argv[2048];
static char g_nextArgv[2048];
static char g_nextNroPath[512];
static bool g_launchedOnce = false;

u64 g_nroAddr = 0;
static u64 g_nroSize = 0;
static NroHeader g_nroHeader;
static bool g_isApplication = 0;
static bool g_isAutomaticGameplayRecording = 0;

static enum {
    CodeMemoryUnavailable    = 0,
    CodeMemoryForeignProcess = BIT(0),
    CodeMemorySameProcess    = BIT(0) | BIT(1),
} g_codeMemoryCapability = CodeMemoryUnavailable;

static Handle g_procHandle;
static void *g_heapAddr;
static size_t g_heapSize;
static u64 g_appletHeapSize = 0;
static u64 g_appletHeapReservationSize = 0;
static u128 g_userIdStorage;
static u8 g_savedTls[0x100];

// Minimize fs resource usage
u32 __nx_fs_num_sessions = 1;
u32 __nx_fsdev_direntry_cache_size = 1;
bool __nx_fsdev_support_cwd = false;

// Used by trampoline.s
Result g_lastRet = 0;

void NX_NORETURN nroEntrypointTrampoline(const ConfigEntry *entries, u64 handle, u64 entrypoint);

void __libnx_initheap(void)
{
    static char g_innerheap[0x10000];

    extern char *fake_heap_start;
    extern char *fake_heap_end;

    fake_heap_start = &g_innerheap[0];
    fake_heap_end   = &g_innerheap[sizeof g_innerheap];
}

static Result readSetting(const char *key, void *buf, size_t size)
{
    Result rc;
    u64 actual_size;
    const char *const section_name = "hbloader";
    rc = setsysGetSettingsItemValueSize(section_name, key, &actual_size);
    if (R_SUCCEEDED(rc) && actual_size != size)
        rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_SUCCEEDED(rc))
        rc = setsysGetSettingsItemValue(section_name, key, buf, size, &actual_size);
    if (R_SUCCEEDED(rc) && actual_size != size)
        rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_FAILED(rc)) memset(buf, 0, size);
    return rc;
}

static void readRomfsText(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t'))
        --n;
    if (n > 0) out[n] = '\0';
}

static void loadForwarderConfig(void)
{
    if (R_FAILED(romfsInit())) return;
    char pathBuf[sizeof(g_defaultNroPath)] = {0};
    char argvBuf[sizeof(g_defaultArgv)] = {0};
    readRomfsText("romfs:/nextNroPath", pathBuf, sizeof(pathBuf));
    readRomfsText("romfs:/nextArgv", argvBuf, sizeof(argvBuf));
    romfsExit();

    if (pathBuf[0] != '\0') {
        memcpy(g_defaultNroPath, pathBuf, sizeof(g_defaultNroPath));
        if (argvBuf[0] != '\0') {
            memcpy(g_defaultArgv, argvBuf, sizeof(g_defaultArgv));
        } else {
            snprintf(g_defaultArgv, sizeof(g_defaultArgv), "\"%s\"", g_defaultNroPath);
        }
    }
}

void __appInit(void)
{
    Result rc;

    Handle dummy;
    rc = svcConnectToNamedPort(&dummy, "ams");
    u32 ams_flag = (R_VALUE(rc) != KERNELRESULT(NotFound)) ? BIT(31) : 0;
    if (R_SUCCEEDED(rc))
        svcCloseHandle(dummy);

    rc = smInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 1));

    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        rc = setsysGetFirmwareVersion(&fw);
        if (R_SUCCEEDED(rc))
            hosversionSet(ams_flag | MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        readSetting("applet_heap_size", &g_appletHeapSize, sizeof(g_appletHeapSize));
        readSetting("applet_heap_reservation_size", &g_appletHeapReservationSize, sizeof(g_appletHeapReservationSize));
        setsysExit();
    }

    rc = fsInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 2));
}

void __wrap_exit(void)
{
    svcExitProcess();
}

static u64 calculateMaxHeapSize(void)
{
    u64 size = 0;
    u64 mem_available = 0, mem_used = 0;

    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);

    if (mem_available > mem_used + 0x200000)
        size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
        size = 0x2000000 * 16;
    if (size > 0x6000000 && g_isAutomaticGameplayRecording)
        size -= 0x6000000;

    return size;
}

static void setupHbHeap(void)
{
    void *addr = NULL;
    u64 size = calculateMaxHeapSize();

    if (!g_isApplication) {
        if (g_appletHeapSize) {
            u64 requested_size = (g_appletHeapSize + 0x1FFFFF) & ~0x1FFFFF;
            if (requested_size < size)
                size = requested_size;
        } else if (g_appletHeapReservationSize) {
            u64 reserved_size = (g_appletHeapReservationSize + 0x1FFFFF) & ~0x1FFFFF;
            if (reserved_size < size)
                size -= reserved_size;
        }
    }

    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc) || addr == NULL)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 9));

    g_heapAddr = addr;
    g_heapSize = size;
}

static void procHandleReceiveThread(void *arg)
{
    Handle session = (Handle)(uintptr_t)arg;
    Result rc;

    void *base = armGetTls();
    hipcMakeRequestInline(base);

    s32 idx = 0;
    rc = svcReplyAndReceive(&idx, &session, 1, INVALID_HANDLE, UINT64_MAX);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 15));

    HipcParsedRequest r = hipcParseRequest(base);
    if (r.meta.num_copy_handles != 1)
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 17));

    g_procHandle = r.data.copy_handles[0];
    svcCloseHandle(session);
}

static void getIsApplication(void)
{
    Result rc;
    u64 flag = 0;
    rc = svcGetInfo(&flag, InfoType_IsApplication, CUR_PROCESS_HANDLE, 0);
    if (R_SUCCEEDED(rc)) {
        g_isApplication = flag != 0;
        return;
    }

    u64 cur_pid = 0;
    rc = svcGetProcessId(&cur_pid, CUR_PROCESS_HANDLE);
    if (R_FAILED(rc)) diagAbortWithResult(rc);

    rc = pmshellInitialize();
    if (R_SUCCEEDED(rc)) {
        u64 app_pid = 0;
        rc = pmshellGetApplicationProcessIdForShell(&app_pid);
        pmshellExit();
        if (cur_pid == app_pid)
            g_isApplication = 1;
    }
}

static void getIsAutomaticGameplayRecording(void)
{
    Result rc;
    if (hosversionBefore(4, 0, 0) || !g_isApplication)
        return;

    u64 cur_progid = 0;
    rc = svcGetInfo(&cur_progid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(rc)) diagAbortWithResult(rc);

    rc = nsInitialize();
    if (R_SUCCEEDED(rc)) {
        NsApplicationControlData data;
        u64 size = 0;
        rc = nsGetApplicationControlData(NsApplicationControlSource_Storage, cur_progid, &data, sizeof(data), &size);
        nsExit();
        if (R_SUCCEEDED(rc) && data.nacp.video_capture == 2)
            g_isAutomaticGameplayRecording = 1;
    }
}

static void getOwnProcessHandle(void)
{
    Result rc;
    Handle server_handle, client_handle;
    rc = svcCreateSession(&server_handle, &client_handle, 0, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 12));

    Thread t;
    rc = threadCreate(&t, &procHandleReceiveThread, (void *)(uintptr_t)server_handle, NULL, 0x1000, 0x20, 0);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 10));

    rc = threadStart(&t);
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 13));

    hipcMakeRequestInline(armGetTls(),
        .num_copy_handles = 1,
    ).copy_handles[0] = CUR_PROCESS_HANDLE;

    svcSendSyncRequest(client_handle);
    svcCloseHandle(client_handle);

    threadWaitForExit(&t);
    threadClose(&t);
}

static bool isKernel5xOrLater(void)
{
    u64 dummy = 0;
    Result rc = svcGetInfo(&dummy, InfoType_UserExceptionContextAddress, INVALID_HANDLE, 0);
    return R_VALUE(rc) != KERNELRESULT(InvalidEnumValue);
}

static bool isKernel4x(void)
{
    u64 dummy = 0;
    Result rc = svcGetInfo(&dummy, InfoType_InitialProcessIdRange, INVALID_HANDLE, 0);
    return R_VALUE(rc) != KERNELRESULT(InvalidEnumValue);
}

static void getCodeMemoryCapability(void)
{
    if (detectMesosphere()) {
        g_codeMemoryCapability = CodeMemorySameProcess;
    } else if (isKernel5xOrLater()) {
        Handle code;
        Result rc = svcCreateCodeMemory(&code, g_heapAddr, 0x1000);
        if (R_SUCCEEDED(rc)) {
            rc = svcControlCodeMemory(code, (CodeMapOperation)-1, 0, 0x1000, 0);
            svcCloseHandle(code);
            g_codeMemoryCapability = (R_VALUE(rc) == KERNELRESULT(InvalidEnumValue))
                                         ? CodeMemorySameProcess
                                         : CodeMemoryForeignProcess;
        }
    } else if (isKernel4x()) {
        g_codeMemoryCapability = CodeMemorySameProcess;
    } else {
        g_codeMemoryCapability = CodeMemoryUnavailable;
    }
}

static bool readFull(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

static Result tryLoadNroFile(const char *path, uint8_t *nrobuf, NroHeader *outHeader)
{
    NroStart *start = (NroStart *)(nrobuf + 0);
    NroHeader *header = (NroHeader *)(nrobuf + sizeof(NroStart));
    uint8_t *rest = (uint8_t *)(nrobuf + sizeof(NroStart) + sizeof(NroHeader));

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return MAKERESULT(Module_HomebrewLoader, 3);

    if (!readFull(fd, start, sizeof(*start)) || !readFull(fd, header, sizeof(*header))) {
        close(fd);
        return MAKERESULT(Module_HomebrewLoader, 4);
    }

    if (header->magic != NROHEADER_MAGIC ||
        header->size < sizeof(NroStart) + sizeof(NroHeader)) {
        close(fd);
        return MAKERESULT(Module_HomebrewLoader, 5);
    }

    u64 total_size = (u64)header->size + (u64)header->bss_size;
    total_size = (total_size + 0xFFF) & ~0xFFFULL;
    if (total_size == 0 || total_size + 0x200000 >= g_heapSize) {
        close(fd);
        return MAKERESULT(Module_HomebrewLoader, 6);
    }

    for (int i = 0; i < 3; i++) {
        if (header->segments[i].file_off >= header->size ||
            header->segments[i].size > header->size ||
            (header->segments[i].file_off + header->segments[i].size) > header->size) {
            close(fd);
            return MAKERESULT(Module_HomebrewLoader, 6);
        }
    }

    size_t rest_size = header->size - (sizeof(NroStart) + sizeof(NroHeader));
    if (!readFull(fd, rest, rest_size)) {
        close(fd);
        return MAKERESULT(Module_HomebrewLoader, 7);
    }

    close(fd);
    // Zero-fill BSS region so reloads never observe stale heap bytes.
    if (header->bss_size > 0)
        memset(nrobuf + header->size, 0, header->bss_size);
    memcpy(outHeader, header, sizeof(*outHeader));
    return 0;
}

void loadNro(void)
{
    NroHeader *header = NULL;
    size_t rw_size = 0;
    Result rc = 0;

    memcpy((u8 *)armGetTls() + 0x100, g_savedTls, 0x100);

    if (g_nroSize > 0) {
        header = &g_nroHeader;
        rw_size = header->segments[2].size + header->bss_size;
        rw_size = (rw_size + 0xFFF) & ~0xFFF;

        svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PreUnloadDll, g_nroAddr, g_nroSize);

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[0].file_off,
            ((u64)g_heapAddr) + header->segments[0].file_off, header->segments[0].size);
        if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 24));

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[1].file_off,
            ((u64)g_heapAddr) + header->segments[1].file_off, header->segments[1].size);
        if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 25));

        rc = svcUnmapProcessCodeMemory(
            g_procHandle, g_nroAddr + header->segments[2].file_off,
            ((u64)g_heapAddr) + header->segments[2].file_off, rw_size);
        if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 26));

        svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PostUnloadDll, g_nroAddr, g_nroSize);
        g_nroAddr = g_nroSize = 0;
    }

    if (g_nextNroPath[0] == '\0') {
        if (g_launchedOnce) {
            // Normal exit from CloudTune NX -> return cleanly to Switch Home Menu.
            svcExitProcess();
        }
        g_launchedOnce = true;
        memcpy(g_nextNroPath, g_defaultNroPath, sizeof(g_nextNroPath));
        memcpy(g_nextArgv, g_defaultArgv, sizeof(g_nextArgv));
    }

    memcpy(g_argv, g_nextArgv, sizeof(g_argv));
    svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PreLoadDll, (uintptr_t)g_argv, sizeof(g_argv));

    uint8_t *nrobuf = (uint8_t *)g_heapAddr;

    rc = fsdevMountSdmc();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 404));

    char targetPath[sizeof(g_nextNroPath)];
    memcpy(targetPath, g_nextNroPath, sizeof(targetPath));
    g_nextNroPath[0] = '\0';

    rc = tryLoadNroFile(targetPath, nrobuf, &g_nroHeader);
    if (R_FAILED(rc)) {
        // Automatic OTA resilience: if primary NRO is missing/corrupt, boot .bak.
        char backupPath[sizeof(targetPath) + 8];
        snprintf(backupPath, sizeof(backupPath), "%s.bak", targetPath);
        rc = tryLoadNroFile(backupPath, nrobuf, &g_nroHeader);
    }

    fsdevUnmountAll();
    if (R_FAILED(rc))
        diagAbortWithResult(rc);

    header = &g_nroHeader;
    size_t total_size = header->size + header->bss_size;
    total_size = (total_size + 0xFFF) & ~0xFFF;

    rw_size = header->segments[2].size + header->bss_size;
    rw_size = (rw_size + 0xFFF) & ~0xFFF;

    virtmemLock();
    void *map_addr = virtmemFindCodeMemory(total_size, 0);
    rc = svcMapProcessCodeMemory(g_procHandle, (u64)map_addr, (u64)nrobuf, total_size);
    virtmemUnlock();
    if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 18));

    rc = svcSetProcessMemoryPermission(
        g_procHandle, (u64)map_addr + header->segments[0].file_off, header->segments[0].size, Perm_R | Perm_X);
    if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 19));

    rc = svcSetProcessMemoryPermission(
        g_procHandle, (u64)map_addr + header->segments[1].file_off, header->segments[1].size, Perm_R);
    if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 20));

    rc = svcSetProcessMemoryPermission(
        g_procHandle, (u64)map_addr + header->segments[2].file_off, rw_size, Perm_Rw);
    if (R_FAILED(rc)) diagAbortWithResult(MAKERESULT(Module_HomebrewLoader, 21));

    u64 nro_size = header->segments[2].file_off + rw_size;
    u64 nro_heap_start = ((u64)g_heapAddr) + nro_size;
    u64 nro_heap_size  = g_heapSize + (u64)g_heapAddr - (u64)nro_heap_start;

    #define M EntryFlag_IsMandatory
    static ConfigEntry entries[] = {
        { EntryType_MainThreadHandle,      0, {0, 0} },
        { EntryType_ProcessHandle,         0, {0, 0} },
        { EntryType_AppletType,            0, {AppletType_LibraryApplet, 0} },
        { EntryType_OverrideHeap,          M, {0, 0} },
        { EntryType_Argv,                  0, {0, 0} },
        { EntryType_NextLoadPath,          0, {0, 0} },
        { EntryType_LastLoadResult,        0, {0, 0} },
        { EntryType_SyscallAvailableHint,  0, {UINT64_MAX, UINT64_MAX} },
        { EntryType_SyscallAvailableHint2, 0, {UINT64_MAX, 0} },
        { EntryType_RandomSeed,            0, {0, 0} },
        { EntryType_UserIdStorage,         0, {(u64)(uintptr_t)&g_userIdStorage, 0} },
        { EntryType_HosVersion,            0, {0, 0} },
        { EntryType_EndOfList,             0, {(u64)(uintptr_t)g_noticeText, sizeof(g_noticeText)} }
    };

    ConfigEntry *entry_AppletType = &entries[2];
    ConfigEntry *entry_Syscalls   = &entries[7];

    if (g_isApplication) {
        entry_AppletType->Value[0] = AppletType_SystemApplication;
        entry_AppletType->Value[1] = EnvAppletFlags_ApplicationOverride;
    }
    if (!(g_codeMemoryCapability & BIT(0)))
        entry_Syscalls->Value[0x4B / 64] &= ~(1UL << (0x4B % 64));
    if (!(g_codeMemoryCapability & BIT(1)))
        entry_Syscalls->Value[0x4C / 64] &= ~(1UL << (0x4C % 64));

    entries[0].Value[0]  = envGetMainThreadHandle();
    entries[1].Value[0]  = g_procHandle;
    entries[3].Value[0]  = nro_heap_start;
    entries[3].Value[1]  = nro_heap_size;
    entries[4].Value[1]  = (u64)(uintptr_t)&g_argv[0];
    entries[5].Value[0]  = (u64)(uintptr_t)&g_nextNroPath[0];
    entries[5].Value[1]  = (u64)(uintptr_t)&g_nextArgv[0];
    entries[6].Value[0]  = g_lastRet;
    entries[9].Value[0]  = randomGet64();
    entries[9].Value[1]  = randomGet64();
    entries[11].Value[0] = hosversionGet();
    entries[11].Value[1] = hosversionIsAtmosphere() ? 0x41544d4f53504852UL : 0;

    g_nroAddr = (u64)map_addr;
    g_nroSize = nro_size;

    svcBreak(BreakReason_NotificationOnlyFlag | BreakReason_PostLoadDll, g_nroAddr, g_nroSize);
    nroEntrypointTrampoline(&entries[0], -1, g_nroAddr);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    memcpy(g_savedTls, (u8 *)armGetTls() + 0x100, 0x100);

    loadForwarderConfig();
    getIsApplication();
    getIsAutomaticGameplayRecording();
    smExit();
    setupHbHeap();
    getOwnProcessHandle();
    getCodeMemoryCapability();
    loadNro();

    svcExitProcess();
    return 0;
}
