// Copyright (c) 2026 Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
//
// C++ exception emergency pool.  The Arduino core's IDF build sets
// CONFIG_COMPILER_CXX_EXCEPTIONS_EMG_POOL_SIZE to 0, so at zero heap a throw
// cannot allocate its own exception object: __cxa_allocate_exception ->
// std::terminate -> abort -> PANIC, and every try/catch(std::bad_alloc) in
// the firmware is dead exactly when it is needed.  libstdc++ asks IDF for the
// pool size through __cxx_eh_arena_size_get(), which IDF defines inside
// startup.c (not overridable), so the link points the symbol here
// (-Wl,--defsym in platformio.ini, which overrides an object definition).  1 KB holds several in-flight bad_allocs
// (~130 B each) and is malloc'd once during static init.

#include <stddef.h>

size_t dw_eh_arena_size_get(void) {
    return 1024;
}

// A throw also needs this task's __cxa_eh_globals, which libstdc++ mallocs
// (plus a pthread TLS node) on the task's FIRST throw -- at zero heap that is
// std::terminate again (DWMP 2026-11-28 coredump: __cxa_throw ->
// __cxa_get_globals).  Each task that runs firmware C++ calls this once at
// start, while the heap is full.
struct __cxa_eh_globals;
struct __cxa_eh_globals* __cxa_get_globals(void);

void dw_prime_eh_globals(void) {
    struct __cxa_eh_globals* volatile g = __cxa_get_globals();
    (void)g;
}
