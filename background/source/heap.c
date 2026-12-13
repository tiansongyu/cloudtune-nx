/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "heap.h"
#include "resources.h"
#include <errno.h>
#include <stdint.h>
#include <sys/reent.h>

#define HEAP_STEP (2u * 1024u * 1024u)
static _Alignas(16) unsigned char emergency_heap[16u * 1024u];
static unsigned char *heap_base;
static size_t heap_break, heap_committed;
static bool emergency;
static Result initial_result, last_result;
static Mutex heap_mutex;

void __libnx_initheap(void) {
    void *base = NULL;
    initial_result = last_result = svcSetHeapSize(&base, 0);
    emergency = R_FAILED(initial_result);
    heap_base = emergency ? emergency_heap : base;
    heap_committed = emergency ? sizeof(emergency_heap) : 0;
    extern char *fake_heap_start, *fake_heap_end;
    fake_heap_start = (char *)heap_base;
    fake_heap_end = (char *)heap_base + heap_committed;
}

void *_sbrk_r(struct _reent *reent, ptrdiff_t inc) {
    mutexLock(&heap_mutex);
    size_t next;
    if (inc < 0) {
        const size_t red = (size_t)(-(inc + 1)) + 1;
        if (red > heap_break) goto exhausted;
        next = heap_break - red;
    } else {
        const size_t lim = emergency ? sizeof(emergency_heap) : ncmMemoryHeapLimit();
        if (heap_break > lim || (size_t)inc > lim - heap_break) {
            last_result = MAKERESULT(Module_Kernel, 132); goto exhausted;
        }
        next = heap_break + (size_t)inc;
    }
    if (next > heap_committed) {
        const size_t sz = (next + HEAP_STEP - 1) & ~(size_t)(HEAP_STEP - 1);
        void *base = NULL;
        if (R_FAILED(last_result = ncmCheckMemoryGrowth(sz - heap_committed)) ||
            R_FAILED(last_result = svcSetHeapSize(&base, sz)))
            goto exhausted;
        heap_committed = sz;
        extern char *fake_heap_end;
        fake_heap_end = (char *)heap_base + heap_committed;
    }
    void *prev = heap_base + heap_break;
    heap_break = next;
    if (inc < 0 && !emergency) {
        const size_t sz = (next + HEAP_STEP - 1) & ~(size_t)(HEAP_STEP - 1);
        void *base = NULL;
        if (sz < heap_committed && R_SUCCEEDED(svcSetHeapSize(&base, sz))) {
            heap_committed = sz;
            extern char *fake_heap_end;
            fake_heap_end = (char *)heap_base + sz;
        }
    }
    mutexUnlock(&heap_mutex);
    return prev;
exhausted:
    reent->_errno = ENOMEM;
    mutexUnlock(&heap_mutex);
    return (void *)-1;
}

Result ncmHeapStartupResult(void) { return initial_result; }
Result ncmHeapLastResult(void) { mutexLock(&heap_mutex); const Result r = last_result; mutexUnlock(&heap_mutex); return r; }
size_t ncmHeapCommittedSize(void) { mutexLock(&heap_mutex); const size_t s = heap_committed; mutexUnlock(&heap_mutex); return s; }
