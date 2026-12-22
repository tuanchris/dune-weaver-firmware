// Copyright (c) 2026 - Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <cstdint>
#include <string>

// Crash recorder that needs no coredump partition (see CrashRecord.cpp).
namespace CrashRecord {
    // Poller breadcrumb: the step the poller task is in.  `where` must outlive
    // the reset (a string literal or a Module name), it is printed next boot.
    void stage(const char* where);

    // Call next to every esp_task_wdt_reset() of the poller and main tasks.
    void fed();

    // The calling task is the main (protocol) loop; call once.
    void watchMain();

    // Double frees skipped since boot (the block was already free).
    uint32_t doubleFrees();

    // Poller: logs each skipped double free (block, both backtraces).
    void poll();

    // The record the last reset left, as text lines (also logged), or "" if
    // there is none.  Clears it: a later boot does not report it again.
    std::string take();
}
