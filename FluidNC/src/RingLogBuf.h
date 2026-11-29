// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

// The byte ring behind RingLog (/sand_log), std-only so [env:tests] covers it.
//
// Positions are absolute byte counts since boot (`total` never rewinds), so a
// reader can copy the log out in small chunks while the writer keeps going:
// it fixes an end position once, and if the writer laps its cursor mid-dump it
// jumps to the oldest surviving byte and resyncs to the next line.  That is
// what lets /sand_log stream from the ring through a small chunk buffer
// instead of first copying all 8 KB into a second static buffer.  All methods
// expect the caller to hold RingLog's lock.
//
// A plain aggregate with no constructor: as a global it is zero-initialized,
// so it can later move to a no-init section that survives a panic reboot.

#include <cstddef>
#include <cstdint>

struct RingLogBuf {
    static constexpr size_t kCap = 8192;  // power of two: total % kCap stays right across uint32 wrap
    static_assert((kCap & (kCap - 1)) == 0, "kCap must be a power of two");

    char     buf[kCap];
    uint32_t total;         // bytes ever written
    uint32_t sessionStart;  // where this boot's lines begin (set after the boot marker)

    void push(char c) {
        buf[total % kCap] = c;
        ++total;
    }

    // Where a dump starts: the oldest byte, moved past the first newline once
    // the ring has wrapped (the oldest line is then usually partial).
    uint32_t dumpStart() const {
        uint32_t pos = total > kCap ? total - kCap : 0;
        if (total >= kCap) {
            skipLine(pos, total);
        }
        return pos;
    }

    // With markPrev, a line from before this boot goes out as "prev [+12] ..."
    // instead of "[+12] ...".  Clients that merge /sand_log by its "[+uptime]"
    // prefix (the app, the Pi host) then skip those lines for timing and reboot
    // detection, exactly as when the ring did not survive reboots, while the
    // text still reaches them.
    static constexpr const char* kPrev    = "prev ";
    static constexpr size_t      kPrevLen = 5;

    // Copy up to `len` bytes from `pos` toward `end`, advancing `pos`.
    // Returns 0 once `pos` reaches `end`.
    size_t read(uint32_t& pos, uint32_t end, char* out, size_t len, bool markPrev = false) const {
        if (total - pos > kCap) {  // the writer overwrote pos: resync
            pos = total - kCap;
            skipLine(pos, end);
        }
        size_t n = 0;
        while (n < len && before(pos, end)) {
            char c = buf[pos % kCap];
            if (markPrev && c == '[' && before(pos, sessionStart) && (pos == 0 || buf[(pos - 1) % kCap] == '\n')) {
                if (len - n > kPrevLen) {
                    for (size_t i = 0; i < kPrevLen; i++) {
                        out[n++] = kPrev[i];
                    }
                } else if (n > 0) {
                    break;  // keep the prefix with its line: next call
                }           // else a buffer too small for any prefix: copy raw
            }
            out[n++] = c;
            ++pos;
        }
        return n;
    }

private:
    static bool before(uint32_t a, uint32_t b) { return static_cast<int32_t>(b - a) > 0; }

    void skipLine(uint32_t& pos, uint32_t end) const {
        while (before(pos, end) && buf[pos % kCap] != '\n') {
            ++pos;
        }
        if (before(pos, end)) {
            ++pos;
        }
    }
};
