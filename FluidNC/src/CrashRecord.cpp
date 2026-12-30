// Copyright (c) 2026 - Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// A crash recorder that needs no coredump partition.
//
// A table first installed before 2026-07-05 and updated by OTA since has no
// coredump partition (OTA never rewrites the partition table), so its panics
// and task-WDT resets left nothing behind but the INFO log ring.  This keeps
// the cause in no-init RAM, which survives the panic reset (as RingLog does),
// and prints it into crash-0.log and the log on the next boot:
//   - the abort()/assert text (panic_abort wrap), or the exception name, PC,
//     EXCCAUSE and EXCVADDR
//   - the backtrace of the panicking context
//   - the poller and main-loop backtraces, read from the frame each task last
//     saved on its stack; left empty when that frame is stale (the task was
//     running), marked "(running on cpuN)"
//   - the task each CPU was running, and when the panic came from an ISR
//     (the task WDT), the backtrace of the task it interrupted
//   - the poller's breadcrumb (which step, since when) and how long ago each
//     WDT-watched task last fed the watchdog: after a task-WDT reset the one
//     at ~120 s is the task that hung
//   - for a heap_caps_free() of a block whose canary is gone (an overrun),
//     the block and the last earlier free of that address
// A free of a block the heap already holds as free (the second free of a
// double free) is skipped instead of asserting: the ESP32 WiFi driver does
// that from its TX-done path, about every two days on one field table
// (2026-12).  The poller logs each one (poll()), /sand_status counts them.
// Decode the PCs against the build's ELF:
//   xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf 0x400d1234 ...
//
// Everything on the panic path runs from IRAM and touches DRAM only: no
// logging, no allocation, no flash-resident code.  Each pointer is checked
// before it is read, because a fault inside the panic handler would cost the
// IDF's own serial dump too.

#include "CrashRecord.h"

#include "Logging.h"

#include <esp_attr.h>
#include <esp_debug_helpers.h>
#include <esp_private/panic_internal.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <soc/soc_memory_types.h>
#include <xtensa/xtensa_context.h>

#include <cstdio>
#include <cstdlib>

extern TaskHandle_t pollingTask;  // Protocol.cpp

namespace {
    constexpr uint32_t kMagic = 0x44574352;  // "DWCR"
    constexpr int      kDepth = 24;
    constexpr int      kFreed     = 128;  // power of two
    constexpr int      kFreeDepth = 5;
    enum { BT_PANIC, BT_POLLER, BT_MAIN, BT_ISR, BT_COUNT };
    const char* const kBtName[BT_COUNT] = { "panic", "poller", "main", "interrupted" };

    // The last free of a heap address.  Kept in a table indexed by a hash of
    // the address, not a ring: the allocator hands the same addresses out again
    // and again, so this reaches much further back for the same 4 KB.
    struct Freed {
        uint32_t     addr;
        TaskHandle_t task;
        TickType_t   tick;
        uint32_t     pc[kFreeDepth];
    };
    Freed s_freed[kFreed];

    struct BadFree {
        uint32_t addr;     // 0 = none
        uint32_t word[3];  // TLSF size word (bit 0: block is free), head canary, size
        Freed    first;    // addr 0 = no earlier free of it on record
    };
    BadFree s_bad;

    // The latest skipped double free, for the poller to log.
    struct Skipped {
        BadFree bad;
        Freed   at;  // the second free
    };
    Skipped           s_skip;
    volatile uint32_t s_skips = 0;

    struct Record {
        uint32_t    magic;
        uint32_t    uptime_ms;
        char        reason[96];
        uint32_t    pc, exccause, excvaddr;
        int32_t     core;
        char        cpu[2][16];  // task running on each CPU
        const char* stage;       // poller breadcrumb
        uint32_t    stage_ms;    // how long the poller had been in it
        uint32_t    fed_ms[2];   // since the poller / main task last fed the WDT
        int8_t      on_cpu[BT_COUNT];  // -1, or the CPU the task was running on
        uint8_t     n[BT_COUNT];
        uint32_t    bt[BT_COUNT][kDepth];
        BadFree     bad;
        uint32_t    first_ms;        // from the first free to the panic
        char        first_task[16];
        uint32_t    skips;     // double frees skipped since boot; the RAM counter dies with the reset
        uint32_t    skip_ms;   // from the last skip to the panic
        uint32_t    skip_addr;
    };
    __NOINIT_ATTR Record rec;

    volatile const char* s_stage      = "boot";
    volatile TickType_t  s_stage_tick = 0;
    volatile TickType_t  s_fed[2]     = { 0, 0 };  // poller, main
    TaskHandle_t         s_main       = nullptr;
    volatile bool        s_aborted    = false;  // rec.reason already holds the abort text

    IRAM_ATTR bool readable(const void* p) { return p && (esp_ptr_byte_accessible(p) || esp_ptr_in_drom(p)); }

    IRAM_ATTR void copy(char* dst, size_t len, const char* src) {
        size_t i = 0;
        if (readable(src)) {
            for (; i + 1 < len && readable(src + i) && src[i]; ++i) {
                dst[i] = src[i];
            }
        }
        dst[i] = '\0';
    }

    IRAM_ATTR uint32_t ms_since(TickType_t then, TickType_t now) { return (now - then) * portTICK_PERIOD_MS; }

    // Same walk as the IDF's own panic backtrace (panic_arch.c print_backtrace).
    IRAM_ATTR uint8_t walk(esp_backtrace_frame_t f, uint32_t* out) {
        uint8_t n = 0;
        out[n++]  = esp_cpu_process_stack_pc(f.pc);
        if (!esp_stack_ptr_is_sane(f.sp)) {
            return n;
        }
        while (n < kDepth && f.next_pc != 0) {
            bool ok  = esp_backtrace_get_next_frame(&f);
            out[n++] = esp_cpu_process_stack_pc(f.pc);
            if (!ok) {
                break;
            }
        }
        return n;
    }

    // A task that is not running left its registers in a frame at
    // pxTopOfStack (FreeRTOS keeps that the TCB's first member): an XtExcFrame
    // when an interrupt switched it out (or, for the task an ISR interrupted,
    // when the ISR was entered), an XtSolFrame (exit == 0) when it yielded.
    IRAM_ATTR uint8_t walk_task(TaskHandle_t t, uint32_t* out) {
        if (!t || !esp_ptr_in_dram(t)) {
            return 0;
        }
        uint32_t top = *reinterpret_cast<const uint32_t*>(t);
        if (!esp_stack_ptr_is_sane(top)) {
            return 0;
        }
        const XtExcFrame* x = reinterpret_cast<const XtExcFrame*>(top);
        if (x->exit != 0) {
            return walk({ uint32_t(x->pc), uint32_t(x->a1), uint32_t(x->a0), x }, out);
        }
        // Solicited: pc is the return address into the yielding function; its
        // caller's a0/a1 sit in the base save area under the frame.
        const XtSolFrame* s = reinterpret_cast<const XtSolFrame*>(top);
        return walk({ uint32_t(s->pc), *reinterpret_cast<const uint32_t*>(top - 12), *reinterpret_cast<const uint32_t*>(top - 16), s },
                    out);
    }

    // Who is freeing, from where.  Inlined so the walk starts in note_free's
    // frame (its first step lands in the wrapper's caller) and stays in IRAM.
    IRAM_ATTR __attribute__((always_inline)) inline void trace(Freed& f, uint32_t a) {
        f.addr = 0;  // a half-written slot matches nothing
        f.task = xTaskGetCurrentTaskHandle();
        f.tick = xTaskGetTickCount();
        int n  = 0;
        if (!xPortInIsrContext()) {
            esp_backtrace_frame_t b = {};
            esp_backtrace_get_start(&b.pc, &b.sp, &b.next_pc);
            while (n < kFreeDepth && b.next_pc != 0 && esp_backtrace_get_next_frame(&b)) {
                uint32_t pc = esp_cpu_process_stack_pc(b.pc);
                if (pc - uint32_t(&free) >= 32) {  // newlib's free() says nothing
                    f.pc[n++] = pc;
                }
            }
        }
        while (n < kFreeDepth) {
            f.pc[n++] = 0;
        }
        f.addr = a;
    }

    // Runs before every heap_caps_free(), in the freeing task; false = skip
    // the free.  The canaries are the ones CONFIG_HEAP_POISONING_LIGHT writes
    // (IDF multi_heap_poisoning.c); a bad one here means the real free is
    // about to assert.  Bit 0 of the TLSF size word (p - 12) is set only
    // while the heap holds the block as free -- also in a stale header left
    // after the block merged into a free neighbour.
    // noinline: the backtrace starts at this function's caller, the wrapper.
    // Not seen: blocks heap_caps_realloc() moved (it frees them internally).
    // ponytail: a block handed out again between the two frees looks in use,
    // so that double free still goes through; catching it needs alloc tracking.
    IRAM_ATTR __attribute__((noinline)) bool note_free(void* p) {
        uint32_t a = uint32_t(p);
        if ((a & 3) || !esp_ptr_byte_accessible(p) || s_bad.addr) {
            return true;
        }
        Freed&          slot  = s_freed[((a >> 2) * 2654435761u) >> (32 - __builtin_ctz(kFreed))];
        const uint32_t* w     = reinterpret_cast<const uint32_t*>(a);
        bool            twice = w[-3] & 1;
        uint32_t        tail  = 0;
        bool            ok    = w[-2] == 0xABBA1234;
        if (ok && esp_ptr_byte_accessible(reinterpret_cast<const void*>(a + w[-1] + 3))) {
            for (int i = 0; i < 4; ++i) {  // unaligned when the size is
                tail |= uint32_t(reinterpret_cast<const uint8_t*>(a)[w[-1] + i]) << (8 * i);
            }
        }
        if (twice || !ok || tail != 0xBAAD5678) {
            BadFree& bad   = twice ? s_skip.bad : s_bad;
            bad.word[0]    = w[-3];
            bad.word[1]    = w[-2];
            bad.word[2]    = w[-1];
            bad.first.addr = 0;
            if (slot.addr == a) {
                bad.first = slot;
            }
            bad.addr = a;
            if (!twice) {
                return true;
            }
            trace(s_skip.at, a);
            s_skips = s_skips + 1;
            return false;
        }
        trace(slot, a);
        return true;
    }

    IRAM_ATTR int8_t running_on(TaskHandle_t t) {
        for (int i = 0; i < portNUM_PROCESSORS; ++i) {
            if (t && xTaskGetCurrentTaskHandleForCPU(i) == t) {
                return i;
            }
        }
        return -1;
    }

    IRAM_ATTR void record(const panic_info_t* info) {
        TickType_t now = xTaskGetTickCount();
        rec.uptime_ms  = now * portTICK_PERIOD_MS;
        if (!s_aborted) {
            copy(rec.reason, sizeof(rec.reason), info->reason);
        }
        rec.core = info->core;
        rec.pc = rec.exccause = rec.excvaddr = 0;
        rec.n[BT_PANIC]                      = 0;
        const XtExcFrame* f                  = static_cast<const XtExcFrame*>(info->frame);
        if (readable(f)) {
            rec.pc          = f->pc;
            rec.exccause    = f->exccause;
            rec.excvaddr    = f->excvaddr;
            rec.n[BT_PANIC] = walk({ uint32_t(f->pc), uint32_t(f->a1), uint32_t(f->a0), f }, rec.bt[BT_PANIC]);
        }
        for (int i = 0; i < 2; ++i) {
            TaskHandle_t t = i < portNUM_PROCESSORS ? xTaskGetCurrentTaskHandleForCPU(i) : nullptr;
            copy(rec.cpu[i], sizeof(rec.cpu[i]), t ? pcTaskGetName(t) : "");
        }
        rec.stage        = const_cast<const char*>(s_stage);
        rec.stage_ms     = ms_since(s_stage_tick, now);
        rec.fed_ms[0]    = ms_since(s_fed[0], now);
        rec.fed_ms[1]    = ms_since(s_fed[1], now);
        rec.on_cpu[BT_PANIC]  = int8_t(info->core);
        rec.on_cpu[BT_POLLER] = running_on(pollingTask);
        rec.on_cpu[BT_MAIN]   = running_on(s_main);
        // A running task's saved frame is stale -- unless an ISR on this CPU
        // interrupted it (the task-WDT abort runs in its ISR), which saved a
        // fresh one at ISR entry.  A task running on the panicking CPU outside
        // an ISR is the panicking context: bt panic already holds it.
        bool in_isr = xPortInIsrContext();
        auto fresh  = [&](int8_t cpu) { return cpu < 0 || (cpu == info->core && in_isr); };
        rec.n[BT_POLLER] = fresh(rec.on_cpu[BT_POLLER]) ? walk_task(pollingTask, rec.bt[BT_POLLER]) : 0;
        rec.n[BT_MAIN]   = fresh(rec.on_cpu[BT_MAIN]) ? walk_task(s_main, rec.bt[BT_MAIN]) : 0;
        // Whatever else the panicking ISR interrupted (the task-WDT case where
        // the poller starves behind a spinning task, e.g. "cpu0 wifi").
        TaskHandle_t victim = in_isr ? xTaskGetCurrentTaskHandleForCPU(info->core) : nullptr;
        rec.on_cpu[BT_ISR]  = -1;
        rec.n[BT_ISR]       = victim && victim != pollingTask && victim != s_main ? walk_task(victim, rec.bt[BT_ISR]) : 0;
        rec.bad             = s_bad;
        rec.first_ms        = ms_since(s_bad.first.tick, now);
        copy(rec.first_task, sizeof(rec.first_task), s_bad.first.addr && s_bad.first.task ? pcTaskGetName(s_bad.first.task) : "");
        rec.skips             = s_skips;
        rec.skip_ms           = ms_since(s_skip.at.tick, now);
        rec.skip_addr         = s_skip.bad.addr;
        rec.magic             = kMagic;  // last: a fault above leaves no half record
    }
}

// -Wl,--wrap=panic_abort: abort(), assert() and the task WDT all end here
// with their text, which the IDF only copies into the panic info later.
extern "C" [[noreturn]] void __real_panic_abort(const char* details);
extern "C" [[noreturn]] IRAM_ATTR void __wrap_panic_abort(const char* details) {
    copy(rec.reason, sizeof(rec.reason), details);
    s_aborted = true;
    __real_panic_abort(details);
}

// -Wl,--wrap=esp_panic_handler: every panic passes here, after the port layer
// has re-enabled the cache and stalled the other CPU, before the IDF's dump.
extern "C" void __real_esp_panic_handler(panic_info_t* info);
extern "C" IRAM_ATTR void __wrap_esp_panic_handler(panic_info_t* info) {
    record(info);
    __real_esp_panic_handler(info);
}

// -Wl,--wrap=heap_caps_free: free(), delete and the WiFi driver all end here.
extern "C" void __real_heap_caps_free(void* p);
extern "C" IRAM_ATTR void __wrap_heap_caps_free(void* p) {
    if (p && !note_free(p)) {
        return;  // already free: the second free of a double free
    }
    __real_heap_caps_free(p);
}

namespace CrashRecord {
    void stage(const char* where) {
        s_stage      = where;
        s_stage_tick = xTaskGetTickCount();
    }

    void fed() {
        TaskHandle_t me = xTaskGetCurrentTaskHandle();
        if (me == pollingTask) {
            s_fed[0] = xTaskGetTickCount();
        } else if (me == s_main) {
            s_fed[1] = xTaskGetTickCount();
        }
    }

    void watchMain() {
        s_main   = xTaskGetCurrentTaskHandle();
        s_fed[1] = xTaskGetTickCount();
    }

    uint32_t doubleFrees() { return s_skips; }

    void poll() {
        static uint32_t logged = 0;
        uint32_t        count  = s_skips;
        if (count == logged) {
            return;
        }
        logged    = count;
        Skipped s = s_skip;  // the free path may overwrite it meanwhile: a mixed line at worst
        char    line[240];
        auto    task = [](TaskHandle_t t) { return t ? pcTaskGetName(t) : "isr"; };
        int     n    = snprintf(line,
                         sizeof(line),
                         "heap: skipped a double free of 0x%08x by %s (%u since boot), words 0x%08x 0x%08x 0x%08x, bt",
                         unsigned(s.bad.addr),
                         task(s.at.task),
                         unsigned(count),
                         unsigned(s.bad.word[0]),
                         unsigned(s.bad.word[1]),
                         unsigned(s.bad.word[2]));
        for (int i = 0; i < kFreeDepth && s.at.pc[i] && n < int(sizeof(line)) - 12; ++i) {
            n += snprintf(line + n, sizeof(line) - n, " 0x%08x", unsigned(s.at.pc[i]));
        }
        log_warn(line);
        n = s.bad.first.addr ? snprintf(line,
                                        sizeof(line),
                                        "heap: earlier free by %s %ums before, bt",
                                        task(s.bad.first.task),
                                        unsigned(ms_since(s.bad.first.tick, s.at.tick))) :
                               snprintf(line, sizeof(line), "heap: no earlier free of it on record");
        for (int i = 0; s.bad.first.addr && i < kFreeDepth && s.bad.first.pc[i]; ++i) {
            n += snprintf(line + n, sizeof(line) - n, " 0x%08x", unsigned(s.bad.first.pc[i]));
        }
        log_warn(line);
    }

    std::string take() {
        if (rec.magic != kMagic) {
            return "";
        }
        rec.magic       = 0;
        auto why        = esp_reset_reason();
        bool crash_boot = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
        if (!crash_boot) {
            return "";  // a power cycle can leave no-init RAM intact: not ours
        }
        rec.reason[sizeof(rec.reason) - 1] = '\0';
        rec.cpu[0][sizeof(rec.cpu[0]) - 1] = '\0';
        rec.cpu[1][sizeof(rec.cpu[1]) - 1] = '\0';

        std::string out;
        char        line[320];
        auto        add = [&](const char* s) {
            out += s;
            out += '\n';
            log_warn(s);
        };
        snprintf(line, sizeof(line), "crash: %s", rec.reason);
        add(line);
        snprintf(line,
                 sizeof(line),
                 "crash: up %us core %d pc 0x%08x exccause %u excvaddr 0x%08x",
                 unsigned(rec.uptime_ms / 1000),
                 int(rec.core),
                 unsigned(rec.pc),
                 unsigned(rec.exccause),
                 unsigned(rec.excvaddr));
        add(line);
        // The breadcrumb is a pointer into this firmware's rodata; print it
        // only if it still points somewhere readable (same image, no OTA).
        const char* stage = esp_ptr_in_drom(rec.stage) || esp_ptr_in_dram(rec.stage) ? rec.stage : "?";
        snprintf(line,
                 sizeof(line),
                 "crash: cpu0 %s, cpu1 %s; poller in %.24s for %ums, fed %ums ago; main fed %ums ago",
                 rec.cpu[0],
                 rec.cpu[1],
                 stage,
                 unsigned(rec.stage_ms),
                 unsigned(rec.fed_ms[0]),
                 unsigned(rec.fed_ms[1]));
        add(line);
        for (int b = 0; b < BT_COUNT; ++b) {
            int n = snprintf(line, sizeof(line), "crash: bt %s", kBtName[b]);
            if (rec.on_cpu[b] >= 0 && b != BT_PANIC) {
                n += snprintf(line + n, sizeof(line) - n, " (running on cpu%d)", int(rec.on_cpu[b]));
            }
            uint8_t count = rec.n[b] <= kDepth ? rec.n[b] : 0;
            for (int i = 0; i < count && n < int(sizeof(line)) - 12; ++i) {
                n += snprintf(line + n, sizeof(line) - n, " 0x%08x", unsigned(rec.bt[b][i]));
            }
            add(line);
        }
        if (rec.skips) {
            snprintf(line,
                     sizeof(line),
                     "crash: %u double frees skipped before it, the last of 0x%08x %ums before",
                     unsigned(rec.skips),
                     unsigned(rec.skip_addr),
                     unsigned(rec.skip_ms));
            add(line);
        }
        if (rec.bad.addr) {
            snprintf(line,
                     sizeof(line),
                     "crash: bad free of 0x%08x, block %s, words 0x%08x 0x%08x 0x%08x",
                     unsigned(rec.bad.addr),
                     (rec.bad.word[0] & 1) ? "already free" : "in use",
                     unsigned(rec.bad.word[0]),
                     unsigned(rec.bad.word[1]),
                     unsigned(rec.bad.word[2]));
            add(line);
            rec.first_task[sizeof(rec.first_task) - 1] = '\0';
            int n = rec.bad.first.addr ? snprintf(line,
                                                  sizeof(line),
                                                  "crash: bt earlier free by %s %ums before",
                                                  rec.first_task,
                                                  unsigned(rec.first_ms)) :
                                         snprintf(line, sizeof(line), "crash: no earlier free of it on record");
            for (int i = 0; rec.bad.first.addr && i < kFreeDepth && rec.bad.first.pc[i]; ++i) {
                n += snprintf(line + n, sizeof(line) - n, " 0x%08x", unsigned(rec.bad.first.pc[i]));
            }
            add(line);
        }
        return out;
    }
}
