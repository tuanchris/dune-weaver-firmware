// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "RingLog.h"

#include "CrashRecord.h"  // panic reason + backtraces the last reset left (DW diag)

#include "Driver/localfs.h"  // localfsName, sdName
#include "Driver/restart.h"  // restart_reason_name()
#include "FluidPath.h"
#include "Job.h"
#include "Logging.h"
#include "Module.h"
#include "Report.h"  // git_info
#include "Settings.h"
#include "SettingsDefinitions.h"  // onoffOptions
#include "TimeKeeper.h"           // Clock::isSet/now for the @epoch field
#include "Types.h"                // state_is, State

#include <Arduino.h>  // millis()
#include <esp_attr.h>
#include <esp_system.h>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>

namespace {
    // kCapacity holds roughly the last 100-150 log lines - enough to see why
    // a day-long playlist ended without competing with the heap the log
    // exists to watch.
    // No-init: survives a warm reset (see RingLog::boot).  _magic tells a
    // ring left by the previous session from power-on garbage.
    constexpr uint32_t        kMagic = 0x44574c47;  // "DWLG"
    __NOINIT_ATTR RingLogBuf _ring;
    __NOINIT_ATTR uint32_t   _magic;
    __NOINIT_ATTR uint32_t   _sdPos;        // ring position already appended to the SD log
    __NOINIT_ATTR uint32_t   _crashStreak;  // crash boots in a row (cleared after 10 healthy min)

    // A boot loop would rotate the first, informative crash log out of
    // crash-0..2 within three boots (and write littlefs on every one), so only
    // the first kMaxLoopSaves crash boots of a streak are saved.
    constexpr uint32_t kMaxLoopSaves = 3;
    std::mutex               _mu;

    // The previous session's range, when it ended in a crash (saveCrash()).
    bool     _crashed    = false;
    bool     _loopSkip   = false;  // a crash boot past kMaxLoopSaves: not saved
    uint32_t _crashStart = 0;
    uint32_t _crashEnd   = 0;

    // Named ringPush, NOT push: inside RingLog::print_msg an unqualified
    // push() resolves to the inherited Channel::push(uint8_t) (member lookup
    // hides namespace scope), which feeds the never-drained input queue --
    // that leak boot-looped a board by exhausting the heap within a minute.
    void ringPush(char c) { _ring.push(c); }
    void ringPush(const char* s) {
        while (*s) {
            _ring.push(*s++);
        }
    }
}

void RingLog::print_msg(MsgLevel level, const char* msg) {
    if (_message_level < level) {
        return;
    }
    // "[+uptime] @epoch " once the clock is set (NTP or the app's time push),
    // else "[+uptime] ".  The epoch rides AFTER the uptime prefix: the app and
    // the Pi host parse only "[+N]" and must keep working unchanged.
    char prefix[32];
    int  n = Clock::isSet() ? snprintf(prefix, sizeof(prefix), "[+%lu] @%lld ", millis() / 1000UL, (long long)Clock::now())
                            : snprintf(prefix, sizeof(prefix), "[+%lu] ", millis() / 1000UL);

    std::lock_guard<std::mutex> lock(_mu);
    for (int i = 0; i < n; ++i) {
        ringPush(prefix[i]);
    }
    for (const char* p = msg; *p; ++p) {
        ringPush(*p);
    }
    ringPush('\n');
}

void RingLog::boot() {
    esp_reset_reason_t why = esp_reset_reason();
    if (why == ESP_RST_POWERON || why == ESP_RST_UNKNOWN || _magic != kMagic) {
        _ring.total  = 0;
        _sdPos       = 0;
        _crashStreak = 0;
        _magic       = kMagic;
        ringPush("=== boot (");
        ringPush(restart_reason_name());
        ringPush(") ===\n");
        _ring.sessionStart = _ring.total;
        return;
    }
    if (static_cast<int32_t>(_ring.total - _sdPos) < 0) {
        _sdPos = _ring.total;  // never ahead of the ring
    }
    _crashed = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT ||
               why == ESP_RST_BROWNOUT;
    _crashStreak = _crashed ? _crashStreak + 1 : 0;
    if (_crashed && _crashStreak > kMaxLoopSaves) {
        _crashed  = false;
        _loopSkip = true;
    }
    if (_crashed) {
        _crashStart = _ring.dumpStart();
        _crashEnd   = _ring.total;
    }
    ringPush("=== reboot (");
    ringPush(restart_reason_name());
    ringPush("), previous session above ===\n");
    _ring.sessionStart = _ring.total;
}

void RingLog::saveCrash() {
    // Logged (into this session's ring and serial) even when no crash log is
    // written below, and cleared either way so a later boot cannot repeat it.
    std::string record = CrashRecord::take();
    if (_loopSkip) {
        _loopSkip = false;
        log_warn("Crash boot " << _crashStreak << " in a row: not saved, crash-0..2.log keep the first ones");
    }
    if (!_crashed || !localfsName) {
        return;
    }
    _crashed        = false;
    std::string dir = std::string("/") + localfsName + "/";
    std::remove((dir + "crash-2.log").c_str());
    std::rename((dir + "crash-1.log").c_str(), (dir + "crash-2.log").c_str());
    std::rename((dir + "crash-0.log").c_str(), (dir + "crash-1.log").c_str());
    FILE* f = std::fopen((dir + "crash-0.log").c_str(), "w");
    if (!f) {
        log_warn("Could not save the pre-reboot log to crash-0.log");
        return;
    }
    std::fprintf(f, "Log before a %s reset, firmware %s\n", restart_reason_name(), git_info);
    std::fputs(record.c_str(), f);
    char     buf[256];
    uint32_t pos = _crashStart;
    size_t   n;
    while ((n = dumpRead(pos, _crashEnd, buf, sizeof(buf))) > 0) {
        std::fwrite(buf, 1, n, f);
    }
    std::fclose(f);
    log_info("Saved the pre-reboot log to crash-0.log");
}

uint32_t RingLog::dumpBegin(uint32_t& end) {
    std::lock_guard<std::mutex> lock(_mu);
    end = _ring.total;
    return _ring.dumpStart();
}

size_t RingLog::dumpRead(uint32_t& pos, uint32_t end, char* out, size_t len, bool markPrev) {
    std::lock_guard<std::mutex> lock(_mu);
    return _ring.read(pos, end, out, len, markPrev);
}

// ---- SD history log ($Log/SD) -------------------------------------------
// Appends whatever the ring gained since the last append to /sd/logs/dw.log,
// so a table's history outlives the 8 KB ring and a power cycle.  Only at
// Idle with no job, at most once a minute: the poller task that runs this
// also feeds the running job's lines, and the SD card is the pattern
// reader's.  Rotates at kMaxBytes (dw.log -> dw.1.log, one generation kept).
// OFF by default: a power cut in the middle of an append can damage the FAT.
bool RingLog::appendToSd() {
    uint32_t end;
    {
        std::lock_guard<std::mutex> lock(_mu);
        end = _ring.total;
    }
    if (end == _sdPos) {
        return true;
    }
    std::error_code ec;
    FluidPath       dir { "/logs", sdName, ec };
    if (ec) {
        return false;
    }
    std::filesystem::create_directory(dir, ec);  // already there is fine
    FluidPath cur { "/logs/dw.log", sdName, ec };
    if (ec) {
        return false;
    }
    constexpr uintmax_t kMaxBytes = 256 * 1024;
    uintmax_t           size      = std::filesystem::file_size(cur, ec);
    if (!ec && size >= kMaxBytes) {
        FluidPath old { "/logs/dw.1.log", sdName, ec };
        std::filesystem::remove(old, ec);
        std::filesystem::rename(cur, old, ec);
    }
    FILE* f = std::fopen(cur.c_str(), "a");
    if (!f) {
        return false;
    }
    char     buf[256];
    uint32_t pos = _sdPos;
    size_t   n;
    bool     ok = true;
    if (end - pos > RingLogBuf::kCap) {  // appends only run at Idle: a long, chatty job can lap the ring
        std::fputs("=== log gap: lines were overwritten before this append ===\n", f);
    }
    while ((n = dumpRead(pos, end, buf, sizeof(buf))) > 0) {
        ok = std::fwrite(buf, 1, n, f) == n && ok;
    }
    ok = std::fclose(f) == 0 && ok;
    if (ok) {
        _sdPos = pos;
    }
    return ok;
}

namespace {
    class SdLog : public Module {
        EnumSetting* _enable = nullptr;
        uint32_t     _lastMs = 0;
        uint32_t     _waitMs = 0;  // first append as soon as the table is idle

    public:
        SdLog(const char* name) : Module(name) {}

        void init() override {
            _enable = holdOk(new EnumSetting("Append the log to /sd/logs/dw.log", EXTENDED, WG, NULL, "Log/SD", 0, &onoffOptions));
        }

        void poll() override {
            static bool healthy = false;
            if (!healthy && millis() > 10UL * 60 * 1000) {
                _crashStreak = 0;  // 10 min up: the next crash starts a new streak
                healthy      = true;
            }
            if (!_enable || !_enable->get() || !state_is(State::Idle) || Job::active()) {
                return;
            }
            uint32_t now = millis();
            if (now - _lastMs < _waitMs) {
                return;
            }
            _lastMs = now;
            try {
                // A failure (no card, full card) backs off to 30 min rather
                // than retrying a dead card every minute.
                _waitMs = RingLog::appendToSd() ? 60 * 1000 : std::min<uint32_t>(_waitMs * 2 + 60 * 1000, 30 * 60 * 1000);
            } catch (const std::exception&) {
                _waitMs = 30 * 60 * 1000;
            }
        }
    };

    ModuleFactory::InstanceBuilder<SdLog> sdlog_module("sd_log", true);
}

RingLog ringLog;
