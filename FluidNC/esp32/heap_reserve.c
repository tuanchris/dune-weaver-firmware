// Copyright (c) 2026 Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
//
// Last-ditch heap headroom.  A 4 KB block is held in reserve; the moment ANY
// allocation fails, IDF's failed-alloc hook frees it and opens a 2 s
// "emergency" window, during which the RX filter admits only frames that help
// the heap recover (WebUI/NetFilter.cpp), mDNS sheds at once and new HTTP
// connections are reset at accept.  malloc/calloc are wrapped
// (-Wl,--wrap in platformio.ini) to retry ONCE after a failure, so the
// allocation that tripped the hook gets the freed reserve.  That matters most
// for lwIP (mem.c allocates through plain malloc), which asserts -> panics
// when a timer re-arm cannot allocate ("sys_timeout_abs ... MEMP_SYS_TIMEOUT
// is empty", DWMP 2026-11-28).  The protocol loop re-arms the reserve once
// the heap has recovered.  This is no garbage collector -- the heap cannot be
// compacted -- it buys one save per crater plus the time to shed load.

#include <stdint.h>
#include <stdlib.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>

#define DW_RESERVE_BYTES 4096

void* __real_malloc(size_t size);
void* __real_calloc(size_t n, size_t size);

static void* volatile    s_reserve;
static volatile uint32_t s_used;
static volatile int64_t  s_emergency_until;
static volatile uint32_t s_failures;

static void on_alloc_failed(size_t size, uint32_t caps, const char* function_name) {
    (void)size, (void)caps, (void)function_name;
    s_failures = s_failures + 1;
    void* r = __atomic_exchange_n(&s_reserve, NULL, __ATOMIC_ACQ_REL);
    if (r) {
        heap_caps_free(r);
        s_used = s_used + 1;
    }
    s_emergency_until = esp_timer_get_time() + 2000000;
}

void* __wrap_malloc(size_t size) {
    void* p = __real_malloc(size);
    if (!p && size) {
        p = __real_malloc(size);  // the failure hook just freed the reserve
    }
    return p;
}

void* __wrap_calloc(size_t n, size_t size) {
    void* p = __real_calloc(n, size);
    if (!p && n && size) {
        p = __real_calloc(n, size);
    }
    return p;
}

void dw_heap_reserve_init(void) {
    heap_caps_register_failed_alloc_callback(on_alloc_failed);
    s_reserve = heap_caps_malloc(DW_RESERVE_BYTES, MALLOC_CAP_8BIT);
}

int dw_heap_emergency(void) {
    return esp_timer_get_time() < s_emergency_until;
}

// Call from a task loop: re-arms the reserve once the heap is healthy again.
// Returns how many times the reserve has been spent since boot.
uint32_t dw_heap_reserve_rearm(void) {
    if (!s_reserve && !dw_heap_emergency() && xPortGetFreeHeapSize() > 32000) {
        void* r        = heap_caps_malloc(DW_RESERVE_BYTES, MALLOC_CAP_8BIT);
        void* expected = NULL;
        if (r && !__atomic_compare_exchange_n(&s_reserve, &expected, r, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            heap_caps_free(r);
        }
    }
    return s_used;
}

uint32_t dw_heap_alloc_failures(void) {
    return s_failures;
}
