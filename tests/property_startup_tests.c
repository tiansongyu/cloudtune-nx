/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Property-based C tests for historical Horizon startup, heap, and resource-guard fixes:
 * - 02027c2: make background startup fail safely and reduce static memory
 * - 7fc23f7: grow background heap on demand to reduce boot2 resource pressure
 * - f8038a9: defer background playback allocation until HOME launch
 * - 78c4bfd: guard background resources (5-quota fail-closed)
 * - 4b60f45: bound background memory for overlay loader coexistence (Normal vs Compact, write-once)
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <sys/wait.h>
#include <unistd.h>

static uint64_t rng_state = 0x4b60f45ULL;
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

/* Kernel & service stubs */
static unsigned char kernel_heap[16u * 1024u * 1024u];
static size_t kernel_size = 0, kernel_limit = sizeof(kernel_heap);
static bool deny_shrink = false;
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
char *fake_heap_start, *fake_heap_end;

static s64 rlimit[5] = {64 * 1024 * 1024, 64, 64, 64, 64};
static s64 rcur[5] = {16 * 1024 * 1024, 8, 8, 8, 8};
static Result rgetinfo_rc = 0, rlimit_rc = 0, rcur_rc = 0;
static unsigned handles_open = 0;

static const char *fail_stage = "";
static unsigned acquired = 0, released = 0;
static bool home_ready = true, process_exited = false;

void mutexLock(Mutex *m) { (void)m; check(pthread_mutex_lock(&heap_lock) == 0, "mutexLock"); }
void mutexUnlock(Mutex *m) { (void)m; check(pthread_mutex_unlock(&heap_lock) == 0, "mutexUnlock"); }
Result svcSetHeapSize(void **addr, size_t size) {
    check(size % (2u * 1024u * 1024u) == 0, "7fc23f7: unaligned kernel heap request");
    if (size < kernel_size && deny_shrink) return 0xD401;
    if (size > kernel_limit) return 0x10801;
    kernel_size = size;
    *addr = kernel_heap;
    return 0;
}
Result svcGetInfo(u64 *out, u32 type, Handle h, u64 sub) {
    (void)h; (void)sub;
    if (type != InfoType_ResourceLimit) return 0x1234;
    if (rgetinfo_rc) return rgetinfo_rc;
    *out = 42;
    ++handles_open;
    return 0;
}
Result svcGetResourceLimitLimitValue(s64 *out, Handle h, LimitableResource r) {
    (void)h;
    if (rlimit_rc) return rlimit_rc;
    *out = rlimit[r];
    return 0;
}
Result svcGetResourceLimitCurrentValue(s64 *out, Handle h, LimitableResource r) {
    (void)h;
    if (rcur_rc) return rcur_rc;
    *out = rcur[r];
    return 0;
}
Result svcCloseHandle(Handle h) {
    (void)h;
    check(handles_open > 0, "svcCloseHandle underflow");
    --handles_open;
    return 0;
}
Result svcSleepThread(s64 ns) { (void)ns; return 0; }
Result svcOutputDebugString(const char *t, size_t n) { (void)t; (void)n; return 0; }
void svcExitProcess(void) { process_exited = true; }
void __libnx_init_time(void) {}

static Result stage_init(const char *name, unsigned bit) {
    if (strcmp(fail_stage, name) == 0) return 0xBEEF;
    check(!(acquired & bit), "02027c2: stage initialized twice");
    acquired |= bit;
    return 0;
}
static void stage_exit(unsigned bit) {
    check((acquired & bit) && !(released & bit), "02027c2: invalid stage teardown");
    released |= bit;
}
Result smInitialize(void) { return stage_init("sm", 1); }
void smExit(void) { stage_exit(1); }
u32 hosversionGet(void) { return strcmp(fail_stage, "setsys") == 0 ? 0 : MAKEHOSVERSION(20, 4, 0); }
void hosversionSet(u32 v) { (void)v; }
Result setsysInitialize(void) { return stage_init("setsys", 2); }
Result setsysGetFirmwareVersion(SetSysFirmwareVersion *v) { *v = (SetSysFirmwareVersion){20, 4, 0}; return 0; }
void setsysExit(void) { stage_exit(2); }
Result fsInitialize(void) { return stage_init("fs", 4); }
void fsExit(void) { stage_exit(4); }
Result fsdevMountSdmc(void) { return stage_init("sdmc", 8); }
int fsdevUnmountDevice(const char *n) { (void)n; stage_exit(8); return 0; }
Result timeInitialize(void) { return stage_init("time", 16); }
void timeExit(void) { stage_exit(16); }
Result socketInitialize(const SocketInitConfig *c) { (void)c; return stage_init("socket", 32); }
void socketExit(void) { stage_exit(32); }
Result pminfoInitialize(void) { return stage_init("pminfo", 64); }
void pminfoExit(void) { stage_exit(64); }
Service *pminfoGetServiceSession(void) { static Service s = {1}; return &s; }
Result stubDispatch(Service *s, u32 cmd, u64 in, u8 *out) {
    (void)s; (void)cmd; (void)in;
    *out = home_ready ? 1 : 0;
    return 0;
}
Result fsOpenSdCardFileSystem(FsFileSystem *fs) { fs->id = 1; return 0; }
Result fsFsCreateDirectory(FsFileSystem *fs, const char *p) { (void)fs; (void)p; return 0; }
Result fsFsCreateFile(FsFileSystem *fs, const char *p, s64 s, u32 o) { (void)fs; (void)p; (void)s; (void)o; return 0; }
Result fsFsDeleteFile(FsFileSystem *fs, const char *p) { (void)fs; (void)p; return 0; }
Result fsFsOpenFile(FsFileSystem *fs, const char *p, u32 m, FsFile *f) { (void)fs; (void)p; (void)m; f->id = 1; return 0; }
Result fsFileSetSize(FsFile *f, s64 s) { (void)f; (void)s; return 0; }
Result fsFileFlush(FsFile *f) { (void)f; return 0; }
Result fsFileWrite(FsFile *f, s64 off, const void *d, u64 sz, u32 o) { (void)f; (void)off; (void)d; (void)sz; (void)o; return 0; }
void fsFileClose(FsFile *f) { f->id = 0; }
void fsFsClose(FsFileSystem *fs) { fs->id = 0; }

#include "../background/source/boot_query.c"
#include "../background/source/boot.c"
#include "../background/source/resources.c"
#include "../background/source/heap.c"
#include "../background/source/startup.c"

static void run_isolated(void (*fn)(void), const char *label) {
    fflush(stdout);
    pid_t pid = fork();
    check(pid >= 0, "fork failed");
    if (pid == 0) {
        fn();
        _exit(0);
    }
    int status = 0;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, label);
}

/* PROP_C1 (78c4bfd, 4b60f45): 500 randomized 5-quota tuples verify fail-closed resource guard
 * and frozen Normal (16 MiB / 8 MiB margin) vs Compact (2 MiB / 3 MiB margin) 12 MiB threshold. */
static void prop_resource_guard_and_budget(void) {
    for (int trial = 0; trial < 500; ++trial) {
        for (int r = 0; r < 5; ++r) {
            rlimit[r] = (r == 0) ? (s64)(rng_next() % (64ULL * 1024 * 1024)) : (s64)(rng_next() % 64);
            rcur[r] = (r == 0) ? (s64)(rng_next() % (64ULL * 1024 * 1024)) : (s64)(rng_next() % 64);
        }
        const s64 mem_free = rlimit[0] - rcur[0];
        bool valid = true;
        for (int r = 0; r < 5; ++r) if (rcur[r] < 0 || rlimit[r] < rcur[r]) valid = false;
        const bool want_work = valid &&
            mem_free >= (s64)ncmSystemMemoryMargin() &&
            (rlimit[1] - rcur[1]) >= 8 &&
            (rlimit[2] - rcur[2]) >= 8 &&
            (rlimit[3] - rcur[3]) >= 2 &&
            (rlimit[4] - rcur[4]) >= 8;
        const bool got_work = ncmCanStartWork();
        check(got_work == want_work, "78c4bfd: 5-quota fail-closed mismatch");
        check(handles_open == 0, "78c4bfd: resource limit handle leaked");
    }
    /* Threshold & write-once immutability check (4b60f45) */
    const s64 normal_min = (s64)(NCM_SYSTEM_MEMORY_MARGIN + NCM_STARTUP_MEMORY_ALLOWANCE);
    rlimit[0] = 32LL * 1024 * 1024;
    for (int i = 1; i < 5; ++i) { rlimit[i] = 64; rcur[i] = 0; }
    /* Compact choice (< normal_min free, >= compact_min free) */
    rcur[0] = rlimit[0] - (normal_min - 1);
    NcmMemoryBudget cand = NcmMemoryBudget_Normal;
    check(R_SUCCEEDED(ncmCheckStartupResources(&cand)) && cand == NcmMemoryBudget_Compact,
          "4b60f45: compact budget not selected below normal threshold");
    check(R_SUCCEEDED(ncmCommitStartupBudget(cand)), "4b60f45: compact budget commit failed");
    const size_t locked_limit = ncmMemoryHeapLimit();
    const size_t locked_margin = ncmSystemMemoryMargin();
    check(locked_limit == NCM_COMPACT_HEAP_LIMIT && locked_margin == NCM_COMPACT_MEMORY_MARGIN,
          "4b60f45: compact budget values wrong");
    /* Now raise free RAM to 32 MiB and call commit again -> MUST stay immutable! */
    rcur[0] = 0;
    check(R_FAILED(ncmCommitStartupBudget(NcmMemoryBudget_Normal)) ||
          (ncmMemoryHeapLimit() == locked_limit && ncmSystemMemoryMargin() == locked_margin),
          "4b60f45: budget mutated after first commit");
    check(ncmMemoryHeapLimit() == locked_limit && ncmSystemMemoryMargin() == locked_margin,
          "4b60f45: locked budget changed");
}

/* PROP_C2 (7fc23f7): 500-op randomized _sbrk_r heap grow/shrink/OOM sequence. */
static void prop_dynamic_heap(void) {
    /* Initialize dynamic heap (zero committed pages) and commit Normal 16 MiB budget */
    __libnx_initheap();
    rlimit[0] = 64LL * 1024 * 1024; rcur[0] = 0;
    for (int i = 1; i < 5; ++i) { rlimit[i] = 64; rcur[i] = 0; }
    NcmMemoryBudget cand = NcmMemoryBudget_Compact;
    check(R_SUCCEEDED(ncmCheckStartupResources(&cand)) && cand == NcmMemoryBudget_Normal, "normal check");
    check(R_SUCCEEDED(ncmCommitStartupBudget(cand)), "normal budget commit");
    check(ncmMemoryHeapLimit() == NCM_NORMAL_HEAP_LIMIT, "expected 16 MiB normal heap");
    check(kernel_size == 0 && ncmHeapCommittedSize() == 0, "f8038a9: heap committed before first allocation");

    struct _reent reent = {0};
    ptrdiff_t used = 0;
    for (int step = 0; step < 500; ++step) {
        const bool grow = (rng_next() % 3) != 0 || used == 0;
        deny_shrink = (rng_next() % 5) == 0;
        if (grow) {
            const ptrdiff_t inc = (ptrdiff_t)((rng_next() % (4u * 1024u * 1024u)) + 1);
            const size_t before_k = kernel_size;
            void *p = _sbrk_r(&reent, inc);
            if (p == (void *)-1) {
                check(reent._errno == ENOMEM, "7fc23f7: failed sbrk missing ENOMEM");
                check(kernel_size >= before_k, "7fc23f7: failed sbrk shrank committed heap");
            } else {
                check((unsigned char *)p == kernel_heap + used, "7fc23f7: sbrk returned wrong break");
                used += inc;
                check((size_t)used <= kernel_size && kernel_size <= ncmMemoryHeapLimit(),
                      "7fc23f7: used/kernel_size out of bounds");
            }
        } else {
            const ptrdiff_t dec = (ptrdiff_t)((rng_next() % (size_t)used) + 1);
            void *p = _sbrk_r(&reent, -dec);
            check(p == (void *)(kernel_heap + used), "7fc23f7: shrink sbrk returned wrong old break");
            used -= dec;
            check((size_t)used <= kernel_size, "7fc23f7: shrink underflowed live break");
        }
    }
    /* Return to 0 -> kernel_size returns to 0 when shrink succeeds */
    deny_shrink = false;
    if (used > 0) check(_sbrk_r(&reent, -used) != (void *)-1, "final shrink");
    check(kernel_size == 0, "7fc23f7: heap did not shrink back to 0");
}

/* PROP_C3 (02027c2, f8038a9): Exhaustive rollback across EVERY startup failure stage. */
static const char *kStages[] = {"sm", "setsys", "fs", "sdmc", "time", "socket", "pminfo"};
static int g_stage_idx = 0;
static void prop_startup_stage_rollback(void) {
    fail_stage = kStages[g_stage_idx];
    rlimit[0] = 64LL * 1024 * 1024; rcur[0] = 0;
    for (int i = 1; i < 5; ++i) { rlimit[i] = 64; rcur[i] = 0; }
    __appInit();
    if (R_SUCCEEDED(ncmStartupResult())) __appExit();
    check(acquired == released, "02027c2: startup rollback leaked initialized service");
    check(kernel_size == 0, "f8038a9: failed startup committed physical heap pages");
}

int main(void) {
    run_isolated(prop_resource_guard_and_budget, "PROP_C1 (78c4bfd, 4b60f45)");
    printf("PASS PROP_C1 (78c4bfd, 4b60f45): 500 5-quota fail-closed + compact/normal immutability\n");
    run_isolated(prop_dynamic_heap, "PROP_C2 (7fc23f7, f8038a9)");
    printf("PASS PROP_C2 (7fc23f7, f8038a9): 500-op randomized _sbrk_r grow/shrink/OOM sequence\n");
    for (size_t i = 0; i < sizeof(kStages) / sizeof(kStages[0]); ++i) {
        g_stage_idx = (int)i;
        run_isolated(prop_startup_stage_rollback, kStages[i]);
    }
    printf("PASS PROP_C3 (02027c2, f8038a9): exhaustive rollback across all %zu startup stages\n",
           sizeof(kStages) / sizeof(kStages[0]));
    printf("ALL property-startup checks passed!\n");
    return 0;
}
