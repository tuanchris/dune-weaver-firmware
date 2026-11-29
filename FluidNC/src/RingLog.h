// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "Channel.h"
#include "RingLogBuf.h"

#include <string>

// Rolling capture of every formatted log line, retrievable over HTTP
// (/sand_log).  On this headless build serial is unattached and the WebSocket
// channel is disabled, so without this the runtime log (playlist finish
// reasons, SD errors, alarms) is emitted into the void.  Complements
// StartupLog, which only covers boot: this ring holds the most recent lines
// from the whole session, each prefixed with uptime seconds.
//
// Registered in allChannels for the lifetime of the process; lines arrive via
// the virtual print_msg fan-out (usually from the output task, but early-boot
// and fallback paths call from other tasks, hence the internal lock).
class RingLog : public Channel {
public:
    RingLog() : Channel("Ring Log") {}
    virtual ~RingLog() = default;

    static constexpr size_t kCapacity = RingLogBuf::kCap;

    // Raw protocol bytes ("ok", status frames) are not log lines; drop them.
    size_t write(uint8_t) override { return 1; }

    void print_msg(MsgLevel level, const char* msg) override;

    // Chunked dump, oldest line first.  dumpBegin() fixes the range [pos, end)
    // once; dumpRead() then copies up to len bytes per call (0 = done).  The
    // lock is held only inside each call, never across the caller's send, so a
    // line logged while the dump is going out (a Low memory warning from the
    // send itself) cannot deadlock and is not chased.  No heap and no 8 KB
    // copy: an 8 KB heap spike from dumping the log mid-pattern once dropped a
    // running table to 7 KB free, and the static copy that replaced it held
    // 8 KB of RAM for good.
    // markPrev: lines from before this boot go out as "prev [+N] ..." (see
    // RingLogBuf) -- for /sand_log, whose clients merge by "[+uptime]".
    static uint32_t dumpBegin(uint32_t& end);
    static size_t   dumpRead(uint32_t& pos, uint32_t end, char* out, size_t len, bool markPrev = false);

    // The ring lives in no-init RAM, so a warm reset (panic, watchdog,
    // brownout, $Bye, OTA) keeps the previous session's lines: /sand_log then
    // shows them above a "=== reboot ===" marker.  A power cycle clears it.
    // boot() must run before the first line is logged.
    static void boot();
    // After a crash reset (panic/watchdog/brownout), write the pre-reboot
    // lines to <localfs>/crash-0.log, keeping the previous two as crash-1/-2,
    // so they outlive a later power cycle.  A boot loop saves only its first
    // three crash boots (a streak ends after 10 healthy minutes), so the most
    // telling log is not rotated out.  Call once localfs is mounted;
    // that is at boot, before any stepping, so the flash write cannot race
    // the step ISR.
    static void saveCrash();
    // $Log/SD: append the lines logged since the last call to /sd/logs/dw.log.
    // Returns false if the card is missing or a write failed.  Called by the
    // SdLog module at Idle only.
    static bool appendToSd();
};

extern RingLog ringLog;
