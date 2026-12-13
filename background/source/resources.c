/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "resources.h"
#include "heap.h"
#include "startup.h"
#include <stdio.h>

static NcmMemoryBudget memory_budget = NcmMemoryBudget_Normal;
static bool budget_committed;

size_t ncmMemoryHeapLimit(void) {
    return memory_budget == NcmMemoryBudget_Compact ? NCM_COMPACT_HEAP_LIMIT : NCM_NORMAL_HEAP_LIMIT;
}
size_t ncmSystemMemoryMargin(void) {
    return memory_budget == NcmMemoryBudget_Compact ? NCM_COMPACT_MEMORY_MARGIN : NCM_SYSTEM_MEMORY_MARGIN;
}
Result ncmCommitStartupBudget(NcmMemoryBudget candidate) {
    if (budget_committed || ncmHeapCommittedSize() != 0 ||
        (candidate != NcmMemoryBudget_Normal && candidate != NcmMemoryBudget_Compact))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memory_budget = candidate; budget_committed = true;
    ncmStartupWrite(candidate == NcmMemoryBudget_Compact ? "memory-policy: compact\n" : "memory-policy: normal\n");
    ncmStartupRecord("memory-reserve-bytes", (Result)ncmSystemMemoryMargin());
    ncmStartupRecord("heap-limit-bytes", (Result)ncmMemoryHeapLimit());
    return 0;
}
Result ncmReadResources(NcmResourceSnapshot *s) {
    u64 val = 0;
    Result rc = svcGetInfo(&val, InfoType_ResourceLimit, INVALID_HANDLE, 0);
    if (R_FAILED(rc)) return rc;
    if (val == INVALID_HANDLE) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    const Handle h = (Handle)val;
    for (unsigned i = 0; i < 5; ++i) {
        rc = svcGetResourceLimitCurrentValue(&s->used[i], h, (LimitableResource)i);
        if (R_SUCCEEDED(rc)) rc = svcGetResourceLimitLimitValue(&s->limit[i], h, (LimitableResource)i);
        if (R_FAILED(rc)) break;
        if (s->used[i] < 0 || s->limit[i] < s->used[i]) { rc = MAKERESULT(Module_Libnx, LibnxError_BadInput); break; }
    }
    svcCloseHandle(h);
    return rc;
}
static Result check_margin(const NcmResourceSnapshot *s, const s64 m[5]) {
    for (unsigned i = 0; i < 5; ++i) if (s->limit[i] - s->used[i] < m[i]) return MAKERESULT(Module_Kernel, 132);
    return 0;
}
Result ncmCheckMemoryGrowth(size_t add) {
    NcmResourceSnapshot s;
    Result rc = ncmReadResources(&s);
    if (R_FAILED(rc)) return rc;
    const u64 avail = (u64)(s.limit[0] - s.used[0]);
    const size_t margin = ncmSystemMemoryMargin();
    return avail < margin || add > avail - margin ? MAKERESULT(Module_Kernel, 132) : 0;
}
Result ncmCheckStartupResources(NcmMemoryBudget *candidate) {
    static const s64 m[5] = {NCM_COMPACT_MEMORY_MARGIN + NCM_COMPACT_HEAP_LIMIT, 16, 16, 4, 16};
    if (!candidate) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    NcmResourceSnapshot s;
    Result rc = ncmReadResources(&s);
    if (R_SUCCEEDED(rc)) rc = check_margin(&s, m);
    if (R_SUCCEEDED(rc))
        *candidate = s.limit[0] - s.used[0] >= NCM_SYSTEM_MEMORY_MARGIN + NCM_STARTUP_MEMORY_ALLOWANCE
                         ? NcmMemoryBudget_Normal : NcmMemoryBudget_Compact;
    return rc;
}
bool ncmCanStartWork(void) {
    const s64 m[5] = {(s64)ncmSystemMemoryMargin(), 8, 8, 2, 8};
    NcmResourceSnapshot s;
    return R_SUCCEEDED(ncmReadResources(&s)) && R_SUCCEEDED(check_margin(&s, m));
}
void ncmStartupRecordResources(const char *stage) {
    ncmStartupRecord(stage, 0);
    NcmResourceSnapshot s;
    Result rc = ncmReadResources(&s);
    if (R_FAILED(rc)) { ncmStartupRecord("resource-query", rc); return; }
    static const char *names[] = {"memory", "threads", "events", "transfer-memory", "sessions"};
    for (unsigned i = 0; i < 5; ++i) {
        char line[160];
        snprintf(line, sizeof(line), "resource %s: used=%lld limit=%lld free=%lld\n", names[i],
                 (long long)s.used[i], (long long)s.limit[i], (long long)(s.limit[i] - s.used[i]));
        ncmStartupWrite(line);
    }
    ncmStartupRecord("heap-committed-bytes", (Result)ncmHeapCommittedSize());
}
