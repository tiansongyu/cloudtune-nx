/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "boot.h"
#include "resources.h"
#include "startup.h"

Result ncmWaitForHomeMenu(void) {
    Result rc = pminfoInitialize();
    ncmStartupRecord("boot-pm-info", rc);
    if (R_FAILED(rc)) return rc;
    for (unsigned i = 0; i < 480; ++i) {
        bool launched = false;
        rc = ncmBootHasHomeMenu(&launched);
        if (R_FAILED(rc) || launched) break;
        if (i % 20 == 0) ncmStartupRecordResources("waiting-home");
        svcSleepThread(250000000);
        rc = MAKERESULT(Module_Libnx, LibnxError_Timeout);
    }
    pminfoExit();
    ncmStartupRecord("boot-home-menu", rc);
    if (R_FAILED(rc)) return rc;
    unsigned healthy = 0;
    NcmMemoryBudget obs = NcmMemoryBudget_Normal;
    for (unsigned i = 0; i < 240; ++i) {
        NcmMemoryBudget cand = obs;
        rc = ncmCheckStartupResources(&cand);
        if (R_FAILED(rc) && rc != MAKERESULT(Module_Kernel, 132)) break;
        if (cand != obs) { obs = cand; healthy = 0; }
        healthy = R_SUCCEEDED(rc) ? healthy + 1 : 0;
        if (i % 20 == 0) ncmStartupRecordResources("waiting-resources");
        svcSleepThread(250000000);
        if (healthy >= 20) {
            rc = ncmCheckStartupResources(&cand);
            if (R_SUCCEEDED(rc) && cand == obs) { rc = ncmCommitStartupBudget(cand); break; }
            if (R_FAILED(rc) && rc != MAKERESULT(Module_Kernel, 132)) break;
            obs = cand; healthy = 0;
        }
        rc = MAKERESULT(Module_Libnx, LibnxError_Timeout);
    }
    ncmStartupRecord("boot-resource-gate", rc);
    return rc;
}
