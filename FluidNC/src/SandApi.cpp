// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  SandApi exposes the sand-table state a custom UI or app needs as JSON,
  riding the existing command dispatch so it works over serial, the
  websocket, and the /command HTTP endpoint with no new web routing:

    $Sand/Status      one JSON object: state, theta/rho, feed, current
                      file + progress, playlist position, LED, quiet
    $Sand/Patterns    JSON array of .thr files in /patterns
    $Sand/Playlists   JSON array of playlist files in /playlists

  Actions stay as the existing commands the UI already drives:
  $SD/Run, $Playlist/Run|Stop|Skip, ! / ~ (pause/resume), $THR/Feed,
  $LED/*, $H.  All three commands are asynchronous so $Sand/Status can
  be polled while a pattern is running.

  See PORTING.md "JSON API" for the full UI<->firmware command map.
*/

#include "SandApi.h"
#include "SandStatus.h"
#include "Playlist.h"
#include "PlaylistParse.h"         // parse_run_args ($Sand/Run value split)
#include "Leds.h"                  // live LED control during a run
#include "LedPalettes.h"           // palette count for /sand_settings

#include "Settings.h"
#include "Report.h"               // state_name()
#ifdef DW_TEST_HOOKS
#    include <esp_heap_caps.h>
#    include <esp_log.h>
#    include <lwip/tcpip.h>
#    include <lwip/priv/tcp_priv.h>
#endif
#include "System.h"               // get_mpos()
#include "Machine/MachineConfig.h"
#include "Kinematics/Kinematics.h"
#include "Kinematics/ThetaRho.h"  // live base-feed override for status + /sand_feed?mm
#include "Job.h"
#include "FluidPath.h"
#include "FileStream.h"           // serve a prebuilt pattern manifest
#include "Protocol.h"            // protocol_request_goto (deferred jog)
#include "Limits.h"              // limitsMin/MaxPosition (goToXY travel clamp)
#include "TimeKeeper.h"          // Clock:: for the time block / sync

#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <WiFi.h>           // WiFi.getHostname() for the status "hostname"
#include <sdkconfig.h>      // CONFIG_IDF_TARGET for the status "mcu"
#include <esp_system.h>     // esp_read_mac() for "mac"
#include "Driver/restart.h"  // restart_reason_name() for "last_reset"
#include "CrashRecord.h"     // doubleFrees() for "double_frees"
#include <esp_timer.h>      // esp_timer_get_time() for the status "uptime"
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block() for "heap_largest"
#include <vector>

namespace {
    const char* settingValue(const char* name) {
        for (Setting* s : Setting::List) {
            if (strcasecmp(s->getName(), name) == 0) {
                return s->getStringValue();
            }
        }
        return nullptr;
    }

    void writeJson(Channel& out, const std::string& json) {
        out.print(json.c_str());
        out.print("\n");
    }

    // Depth-first walk of an SD folder, emitting files as JSON-array elements
    // ("<subdir>/<file>") so patterns organised in subfolders are listed too.
    //
    // CRASH SAFETY: the ESP32 heap is small and fragmented (WiFi + web server),
    // and the real library is large (1000+ .thr).  Building the whole ~50 KB
    // list as one string risks a bad_alloc -> std::terminate -> panic, so we
    // stream instead: append into a small buffer and flush it through `emit`
    // (chunked HTTP / channel write) whenever it crosses kFlushAt, keeping RAM
    // bounded regardless of file count.  Depth is capped; hidden / macOS-metadata
    // names (".DS_Store", "._foo.thr") and hidden subdirs (".Trashes") are
    // skipped.
    constexpr size_t kBufReserve   = 2048;
    constexpr size_t kFlushAt      = 1536;  // < reserve, so the buffer never reallocs

    // Optional prebuilt catalog (full recursive .thr list as a JSON array); the
    // host regenerates + uploads it when patterns change.  Served verbatim by
    // /sand_patterns when present.
    constexpr const char* kPatternManifest = "/patterns/index.json";

    // Case-insensitive "does name end with one of ext" where ext is a
    // space-separated list (PlaylistParse::has_ext_in, std-only + unit-tested);
    // a null/empty ext matches everything.
    bool hasExt(const std::string& name, const char* ext) {
        return PlaylistParse::has_ext_in(name, ext);
    }

    // Emits the matching files in ONE folder (non-recursive) as JSON-array
    // elements, keeping only names ending in `ext` (e.g. ".thr"), flushing
    // through `emit` as the buffer fills.
    //
    // Deliberately NOT recursive: the real library is ~1000 .thr nested several
    // levels deep on a slow 8 MHz SD, and a full recursive walk froze the
    // single-threaded web server for minutes.  The app owns the full catalog
    // and runs patterns by full path (e.g. $Sand/Run=/patterns/sub/x.thr), so
    // this endpoint is just a fast top-level convenience / fallback.
    void appendFilesJson(const stdfs::path& dir, const char* ext, std::string& buf, bool& first, const SandApi::JsonSink& emit) {
        for (auto const& entry : stdfs::directory_iterator { dir }) {
            std::string fname = entry.path().filename().c_str();
            if (fname.empty() || fname[0] == '.') {
                continue;
            }
            bool isdir = false;
            try {
                isdir = entry.is_directory();
            } catch (...) {
                continue;  // unstattable entry -> skip, don't abort the whole list
            }
            if (isdir || !hasExt(fname, ext)) {
                continue;  // subdirs are the app's job; skip non-matching files
            }
            {
                if (!first) {
                    buf += ',';
                }
                first = false;
                SandStatus::append_escaped(buf, fname.c_str());
                if (buf.size() >= kFlushAt) {
                    emit(buf.data(), buf.size());
                    buf.clear();
                }
            }
        }
    }

    Error sandStatus(const char* value, AuthenticationLevel auth_level, Channel& out) {
        writeJson(out, SandApi::statusJson());
        return Error::Ok;
    }

    // Stream the JSON array straight to the channel so a 1000+ pattern list is
    // never assembled as one big string (heap-safe).
    void streamToChannel(const char* folder, const char* ext, Channel& out) {
        SandApi::streamDirJson(folder, ext, [&out](const char* data, size_t len) {
            out.write(reinterpret_cast<const uint8_t*>(data), len);
        });
        out.print("\n");
    }

    Error sandPatterns(const char* value, AuthenticationLevel auth_level, Channel& out) {
        SandApi::streamPatterns([&out](const char* data, size_t len) {
            out.write(reinterpret_cast<const uint8_t*>(data), len);
        });
        out.print("\n");
        return Error::Ok;
    }

    Error sandPlaylists(const char* value, AuthenticationLevel auth_level, Channel& out) {
        streamToChannel("/playlists", ".txt", out);
        return Error::Ok;
    }

    // $Sand/Run=<file> [clear=<mode>] -- run one pattern, optionally preceded by
    // a clear (the host's "pre_execution").  The clear is sequenced by the
    // Playlist state machine so the firmware is the single source of truth for
    // the adaptive/random selection.  Filenames may contain spaces, so the
    // optional "clear=<mode>" must be the last token and everything before it
    // is the path (PlaylistParse::parse_run_args).
    Error sandRun(const char* value, AuthenticationLevel auth_level, Channel& out) {
        std::string path, clearMode;
        if (!PlaylistParse::parse_run_args(value ? value : "", path, clearMode)) {
            log_error_to(out, "Usage: $Sand/Run=<file> [clear=none|adaptive|in|out|sideway|random]");
            return Error::InvalidValue;
        }
        return Playlist::runSingle(path.c_str(), clearMode.c_str(), out);
    }

    // $Sand/Led=<key>=<val> [<key>=<val> ...] -- live LED control that works
    // while a pattern is running (the $LED/* settings are idle-gated).
    Error sandLed(const char* value, AuthenticationLevel auth_level, Channel& out) {
        if (!value || !*value) {
            log_error_to(out, "Usage: $Sand/Led=effect=fire palette=ocean brightness=120");
            return Error::InvalidValue;
        }
        return static_cast<Error>(SandApi::applyLed(value, out));
    }

    // $Sand/Goto theta=<rad> rho=<0..1> (round tables) or x=<mm> y=<mm>
    // (cartesian/CoreXY tables) -- jog to an absolute position for manual
    // positioning between patterns (at least one axis, forms not mixable).
    Error sandGoto(const char* value, AuthenticationLevel auth_level, Channel& out) {
        std::string v = value ? value : "";
        bool        hasTheta = false, hasRho = false, hasX = false, hasY = false;
        float       theta = 0.0f, rho = 0.0f, x = 0.0f, y = 0.0f;
        size_t      i = 0;
        while (i < v.size()) {
            size_t b = v.find_first_not_of(" \t,&", i);
            if (b == std::string::npos) {
                break;
            }
            size_t      e     = v.find_first_of(" \t,&", b);
            std::string token = v.substr(b, e == std::string::npos ? std::string::npos : e - b);
            i                 = e == std::string::npos ? v.size() : e + 1;
            size_t eq = token.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            std::string key = token.substr(0, eq);
            float       val = strtof(token.c_str() + eq + 1, nullptr);
            if (strcasecmp(key.c_str(), "theta") == 0) {
                theta    = val;
                hasTheta = true;
            } else if (strcasecmp(key.c_str(), "rho") == 0) {
                rho    = val;
                hasRho = true;
            } else if (strcasecmp(key.c_str(), "x") == 0) {
                x    = val;
                hasX = true;
            } else if (strcasecmp(key.c_str(), "y") == 0) {
                y    = val;
                hasY = true;
            }
        }
        Error err;
        if ((hasX || hasY) && (hasTheta || hasRho)) {
            err = Error::InvalidValue;  // mixed forms
        } else if (hasX || hasY) {
            err = SandApi::goToXY(hasX, x, hasY, y);
        } else {
            err = SandApi::goTo(hasTheta, theta, hasRho, rho);
        }
        if (err == Error::InvalidValue) {
            log_error_to(out, "Usage: $Sand/Goto theta=<rad> rho=<0..1> | x=<mm> y=<mm> (at least one, forms not mixable)");
        } else if (err == Error::IdleError) {
            log_error_to(out, "goto requires idle (home first / stop the pattern)");
        } else if (err == Error::InvalidStatement) {
            const char* hint = Kinematics::ThetaRho::active() ? "this table is polar: use theta=<rad> rho=<0..1>" :
                                                                "this table is cartesian: use x=<mm> y=<mm>";
            log_error_to(out, hint);
        }
        return err;
    }

    // $Sand/Home -- home the table honoring $Sand/HomingMode (sensor $H vs
    // crash-into-stop).  Same entry point as the /sand_home route and the boot
    // startup line; flags the request and lets protocol_main_loop run it in the
    // main task (homing must not run in the web/command task -- see Protocol.cpp).
    Error sandHome(const char* value, AuthenticationLevel auth_level, Channel& out) {
        protocol_do_start_home();
        return Error::Ok;
    }

    // Asynchronous so $Sand/Status reports while a pattern is running.
    UserCommand sandStatusCmd(NULL, "Sand/Status", sandStatus, nullptr, WG, false);
    // Un-gated: the home request is just a flag; the main loop runs it only when
    // Idle/Alarm, so it is safe to accept from any state.
    UserCommand sandHomeCmd(NULL, "Sand/Home", sandHome, nullptr, WG, false);
    UserCommand sandPatternsCmd(NULL, "Sand/Patterns", sandPatterns, nullptr, WG, false);
    UserCommand sandPlaylistsCmd(NULL, "Sand/Playlists", sandPlaylists, nullptr, WG, false);
    UserCommand sandRunCmd(NULL, "Sand/Run", sandRun, nullptr, WG, false);
    // cmdChecker = nullptr, so this is NOT idle-gated -- usable mid-pattern.
    UserCommand sandLedCmd(NULL, "Sand/Led", sandLed, nullptr, WG, false);
    // goTo() checks Idle itself (so it can report a clear error), so leave this
    // un-gated rather than letting the generic idle gate reject it first.
    UserCommand sandGotoCmd(NULL, "Sand/Goto", sandGoto, nullptr, WG, false);

#ifdef DW_TEST_HOOKS
    // HIL-only crash plumbing probes, compiled ONLY with -DDW_TEST_HOOKS (never
    // in a release).  $Test/Panic aborts, to prove a coredump lands in flash.
    // $Test/Exhaust[=ms] allocates until malloc fails, logs through ESP_LOGE at
    // zero heap (the field abort route), holds for ms, then frees everything.
    Error testPanic(const char*, AuthenticationLevel, Channel&) {
        abort();
    }
    // Grab every free block down to pointer size onto a list; returns bytes taken.
    size_t grabAll(void*& head) {
        size_t taken = 0;
        for (size_t sz = 16384; sz >= sizeof(void*); sz /= 2) {
            while (void* p = heap_caps_malloc(sz, MALLOC_CAP_8BIT)) {
                *static_cast<void**>(p) = head;
                head                    = p;
                taken += sz;
            }
        }
        return taken;
    }
    void freeAll(void*& head) {
        while (head) {
            void* next = *static_cast<void**>(head);
            heap_caps_free(head);
            head = next;
        }
    }
    // $Test/Exhaust=<ms>,bg: hold the heap at zero from a separate task, re-grabbing
    // whatever other tasks free every 5 ms, so the web server, WiFi, lwIP and the
    // playlist all keep running -- and allocating -- against an empty heap.
    void exhaustTask(void* arg) {
        int      hold_ms = int(intptr_t(arg));
        void*    head    = nullptr;
        size_t   taken   = grabAll(head);
        size_t   left    = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        uint32_t end     = millis() + hold_ms;
        while (int32_t(end - millis()) > 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            taken += grabAll(head);
        }
        freeAll(head);
        log_info("Test/Exhaust bg survived: took " << taken << " bytes, " << left << " left, held " << hold_ms << " ms");
        vTaskDelete(nullptr);
    }
    Error testExhaust(const char* value, AuthenticationLevel, Channel& out) {
        int hold_ms = value ? atoi(value) : 0;
        if (value && strstr(value, "bg")) {
            xTaskCreatePinnedToCore(exhaustTask, "dwexhaust", 4096, reinterpret_cast<void*>(intptr_t(hold_ms)), 10, nullptr, 1);
            return Error::Ok;
        }
        void*  head    = nullptr;  // each block stores the previous block's pointer
        size_t taken   = 0;
        for (size_t sz = 16384; sz >= sizeof(void*); sz /= 2) {
            while (void* p = heap_caps_malloc(sz, MALLOC_CAP_8BIT)) {
                *static_cast<void**>(p) = head;
                head                    = p;
                taken += sz;
            }
        }
        size_t left = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        ESP_LOGE("dwtest", "heap exhausted: took %u, %u left", (unsigned)taken, (unsigned)left);
        // A throw at zero heap: without an emergency pool this terminates.
        bool caught = false;
        try {
            std::string s(512, 'x');
        } catch (const std::bad_alloc&) {
            caught = true;
        }
        if (hold_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(hold_ms));
        }
        while (head) {
            void* next = *static_cast<void**>(head);
            heap_caps_free(head);
            head = next;
        }
        log_info("Test/Exhaust survived: took " << taken << " bytes, " << left << " left, held " << hold_ms << " ms, bad_alloc "
                                                << (caught ? "caught" : "NOT thrown"));
        return Error::Ok;
    }
    // $Test/Tcp: census of lwIP TCP PCBs by state, walked in the tcpip thread.
    struct TcpCensus {
        uint16_t          st[11];
        uint16_t          tw, segs, listen_pending;
        SemaphoreHandle_t done;
    };
    void tcpCensus(void* arg) {
        auto* c = static_cast<TcpCensus*>(arg);
        for (tcp_pcb* p = tcp_active_pcbs; p; p = p->next) {
            if (p->state < 11) {
                c->st[p->state]++;
            }
            for (tcp_seg* s = p->unsent; s; s = s->next) {
                c->segs++;
            }
            for (tcp_seg* s = p->unacked; s; s = s->next) {
                c->segs++;
            }
        }
        for (tcp_pcb* p = tcp_tw_pcbs; p; p = p->next) {
            c->tw++;
        }
#    if TCP_LISTEN_BACKLOG
        for (tcp_pcb_listen* l = tcp_listen_pcbs.listen_pcbs; l; l = l->next) {
            c->listen_pending += l->accepts_pending;
        }
#    endif
        xSemaphoreGive(c->done);
    }
    Error testTcp(const char*, AuthenticationLevel, Channel& out) {
        TcpCensus c = {};
        c.done      = xSemaphoreCreateBinary();
        if (!c.done || tcpip_callback(tcpCensus, &c) != ERR_OK || !xSemaphoreTake(c.done, pdMS_TO_TICKS(2000))) {
            return Error::AnotherInterfaceBusy;  // never free c while the callback may still run
        }
        vSemaphoreDelete(c.done);
        log_info_to(out,
                    "Test/Tcp SYN_RCVD=" << c.st[SYN_RCVD] << " EST=" << c.st[ESTABLISHED] << " FIN_WAIT_1=" << c.st[FIN_WAIT_1]
                                         << " FIN_WAIT_2=" << c.st[FIN_WAIT_2] << " CLOSE_WAIT=" << c.st[CLOSE_WAIT] << " CLOSING="
                                         << c.st[CLOSING] << " LAST_ACK=" << c.st[LAST_ACK] << " TIME_WAIT=" << c.tw << " segs="
                                         << c.segs << " accepts_pending=" << c.listen_pending << " heap=" << xPortGetFreeHeapSize());
        return Error::Ok;
    }
    UserCommand testTcpCmd(NULL, "Test/Tcp", testTcp, nullptr, WG, false);
    // Crash-record probes (CrashRecord.cpp), each run in the calling task --
    // the poller, for /command and serial.  $Test/Hang blocks it 130 s (task
    // WDT, poller blocked); $Test/Spin busy-loops 130 s (task WDT, poller
    // running); $Test/DoubleFree frees one block twice (the field signature);
    // $Test/Null stores through a null pointer (an exception, not abort()).
    Error testHang(const char*, AuthenticationLevel, Channel&) {
        vTaskDelay(pdMS_TO_TICKS(130000));
        return Error::Ok;
    }
    Error testSpin(const char*, AuthenticationLevel, Channel&) {
        for (uint32_t end = millis() + 130000; int32_t(end - millis()) > 0;) {}
        return Error::Ok;
    }
    Error testDoubleFree(const char* v, AuthenticationLevel, Channel&) {
        void* volatile p = heap_caps_malloc(64, MALLOC_CAP_8BIT);
        // free() is the WiFi driver's route; =caps frees without it.
        void (*volatile f)(void*) = v && *v ? heap_caps_free : free;
        f(p);
        f(p);
        return Error::Ok;
    }
    Error testNull(const char*, AuthenticationLevel, Channel&) {  // StoreProhibited, not abort()
        *static_cast<volatile int*>(nullptr) = 0;
        return Error::Ok;
    }
    // $Test/Starve: a core-0 task above the poller's priority spins 130 s, so
    // the poller starves while preempted (task WDT, "bt interrupted" = spinner).
    void starveTask(void*) {
        for (uint32_t end = millis() + 130000; int32_t(end - millis()) > 0;) {}
        vTaskDelete(nullptr);
    }
    Error testStarve(const char*, AuthenticationLevel, Channel&) {
        xTaskCreatePinnedToCore(starveTask, "dwstarve", 2048, nullptr, 5, nullptr, 0);
        return Error::Ok;
    }
    UserCommand testPanicCmd(NULL, "Test/Panic", testPanic, nullptr, WG, false);
    UserCommand testStarveCmd(NULL, "Test/Starve", testStarve, nullptr, WG, false);
    UserCommand testNullCmd(NULL, "Test/Null", testNull, nullptr, WG, false);
    UserCommand testHangCmd(NULL, "Test/Hang", testHang, nullptr, WG, false);
    UserCommand testSpinCmd(NULL, "Test/Spin", testSpin, nullptr, WG, false);
    UserCommand testDoubleFreeCmd(NULL, "Test/DoubleFree", testDoubleFree, nullptr, WG, false);
    UserCommand testExhaustCmd(NULL, "Test/Exhaust", testExhaust, nullptr, WG, false);
#endif
}

const char* SandApi::macAddress() {
    // Burned-in STA MAC, independent of WiFi state (works in AP mode too).
    static char mac[18] = { 0 };
    if (!mac[0]) {
        uint8_t m[6];
        esp_read_mac(m, ESP_MAC_WIFI_STA);
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    }
    return mac;
}

// Shared status builder.  Defined outside the anonymous namespace so the web
// server's /sand_status route can reuse it; it still sees the file-local
// settingValue() helper above (internal linkage, visible for the rest of the TU).
std::string SandApi::statusJson() {
    SandStatus::Data d;
    d.state = state_name();

    // Which coordinate model the client should render: theta/rho for the round
    // ThetaRho tables, x/y mm for a cartesian (CoreXY) gantry playing G-code.
    d.kinematics = config->_kinematics ? config->_kinematics->system_name() : "";
    d.cartesian  = !Kinematics::ThetaRho::active();

    // get_mpos() already returns the cartesian (theta, rho) machine position
    // (it runs motors_to_cartesian internally, see motor_steps_to_mpos), so use
    // it directly.  Re-applying motors_to_cartesian here double-transformed it
    // (theta came out ~7.96x too small and rho mis-coupled).
    if (float* mpos = get_mpos()) {
        d.theta = mpos[X_AXIS];
        d.rho   = mpos[Y_AXIS];
    }

    // Base feed is a ThetaRho concept ($THR/Feed drives the translated .thr
    // moves).  A G-code pattern on a cartesian table carries its own F words,
    // so feed stays 0 there and speed control is the feed_override percent.
    if (!d.cartesian) {
        if (const char* feed = settingValue("THR/Feed")) {
            d.feed = strtof(feed, nullptr);
        }
        // Reflect a live /sand_feed?mm base-feed override active during a run.
        if (int live = Kinematics::ThetaRho::effectiveFeed(); live >= 0) {
            d.feed = static_cast<float>(live);
        }
    }
    // Live override (set by /sand_feed) so the app can read back the effective
    // rate: effective mm/min = feed * feed_override / 100.
    d.feed_override = sys.f_override;

    // Single locked fetch of the job source (runs in the poller task, which is
    // also the only task that pops, so the returned pointer stays valid here).
    if (JobSource* src = Job::source()) {
        Channel* ch = src->channel();
        d.running   = true;
        d.file      = ch->name();
        d.progress  = SandStatus::parse_sd_percent(ch->_progress);
        // Wall-clock seconds since this file job started (InputFile stamps its own
        // start; a fresh object per pattern makes it reset per run and per clear).
        // Monotonic esp_timer, same clock as uptime — no wall-clock/tz dependency.
        if (int64_t start = ch->jobStartMicros(); start >= 0) {
            d.elapsed = static_cast<long>((esp_timer_get_time() - start) / 1000000);
        }
    }

    Playlist::RuntimeStatus rs;
    if (Playlist::runtimeStatus(rs)) {
        d.playlist_active            = rs.active;
        d.playlist_index             = rs.index;
        d.playlist_total             = rs.total;
        d.playlist_pause_remaining   = rs.pause_remaining;
        d.playlist_pause_total       = rs.pause_total;
        d.playlist_name              = rs.name;
        d.playlist_next              = rs.next;
        d.playlist_last              = rs.last;
        d.playlist_clearing          = rs.clearing;
        d.quiet                      = rs.quiet;
    }

    // During a pre-execution clear the running file is the CLEAR pattern, not the
    // one the user picked; we report the clear file's own progress (file stays the
    // clear file and the "clearing" flag marks the phase, so clients can show e.g.
    // a separate "clearing" bar that resets when the real pattern starts).

    // Report progress as a 0..1 fraction; keep the <0 "unknown" sentinel as-is.
    // (executed_percent / parse_sd_percent stay in percent internally so their
    // unit tests are unaffected; we scale only at the reporting boundary.)
    if (d.progress >= 0.0f) {
        d.progress /= 100.0f;
    }

    if (const char* effect = settingValue("LED/Effect")) {
        d.has_led    = true;
        d.led_effect = effect;
        if (const char* b = settingValue("LED/Brightness")) {
            d.led_brightness = atoi(b);
        }
        // Reflect any live override active during a run.
        if (Leds* leds = Leds::instance()) {
            if (const char* le = leds->liveEffect()) {
                d.led_effect = le;
            }
            int lb = leds->liveBrightness();
            if (lb >= 0) {
                d.led_brightness = lb;
            }
            // ... and what the strip is really showing, which a Run/Idle state
            // hook or Still Sands can hold different from the chosen effect.
            d.led_active   = leds->activeEffect();
            d.led_override = leds->overrideSource();
            d.led_rgbw     = leds->rgbw();
        }
    }

    // Health block: SD readability (from the boot-time probe), why the last
    // reboot happened, and uptime so the app can spot silent reboots between
    // polls.  esp_timer_get_time is 64-bit us, so no millis()-style wrap.
    d.has_sd     = config->_sdCard != nullptr;
    d.sd_ok      = sdOk();
    d.last_reset = restart_reason_name();
    d.uptime     = static_cast<long>(esp_timer_get_time() / 1000000);

    // Heap trend: total flat + heap_largest decaying = fragmentation heading
    // for an OOM panic; total declining = a real leak.  heapLowWater is
    // maintained by the protocol loop (Protocol.cpp).
    d.heap         = static_cast<long>(xPortGetFreeHeapSize());
    d.heap_min     = static_cast<long>(heapLowWater);
    d.heap_largest = static_cast<long>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    d.double_frees = static_cast<long>(CrashRecord::doubleFrees());

    // Firmware version so the app can offer updates and verify one took
    // after POST /updatefw.
    d.fw = git_info;

    // Build target ("esp32"/"esp32s3") so OTA clients flash the matching
    // MCU-prefixed release image — the chip-ID check that rejects a wrong one
    // only fires after the whole upload (Update.end), so this is the only way
    // to pick right up front.
    d.mcu = CONFIG_IDF_TARGET;

    // Stable identity: hardware MAC + configured hostname, so clients can
    // dedupe this table across discovery paths and DHCP changes.
    d.mac      = SandApi::macAddress();
    d.hostname = WiFi.getHostname();

    // Splice in the wall-clock block (kept here so SandStatus stays time-free).
    std::string json = SandStatus::encode(d);
    if (!json.empty() && json.back() == '}') {
        json.pop_back();
        json += ",\"time\":";
        json += timeJson();
        json += '}';
    }
    return json;
}

void SandApi::streamPatterns(const JsonSink& emit) {
    // Prefer a prebuilt manifest (/patterns/index.json): the full library is
    // ~1000 .thr nested deep on a slow SD, so an on-device recursive walk froze
    // the single-threaded server for minutes.  The app/host generates the
    // manifest offline and pushes it; here we just stream that one file (a fast
    // sequential read).  If it's absent (or the SD is down), fall back to a live
    // top-level listing so the endpoint still works.
    try {
        FileStream f(kPatternManifest, "r", "sd");
        char       chunk[1024];
        size_t     n;
        while ((n = f.read(chunk, sizeof(chunk))) > 0) {
            emit(chunk, n);
        }
        return;
    } catch (...) {
        // no manifest / SD unavailable -> live listing below
    }
    streamDirJson("/patterns", PlaylistParse::kPatternExts, emit);
}

// Content-hash ETag cache for /patterns/index.json.  Keyed on file size: an
// unchanged size reuses the cached hash (no read); a size change or an explicit
// invalidatePatternsEtag() (manifest re-upload) forces one recompute.  A
// same-size content change without going through the upload path is the only
// gap, and the host regenerates the whole manifest (size almost always shifts),
// so it doesn't arise in practice; the manual "Refresh library" is the backstop.
static bool     s_patterns_etag_valid = false;
static size_t   s_patterns_etag_size  = 0;
static uint32_t s_patterns_etag_hash  = 0;

void SandApi::invalidatePatternsEtag() {
    s_patterns_etag_valid = false;
}

const char* SandApi::patternManifestPath() {
    return kPatternManifest;
}

bool SandApi::patternsEtag(std::string& etagOut) {
    try {
        FileStream f(kPatternManifest, "r", "sd");
        size_t     size = f.size();
        uint32_t   hash;
        if (s_patterns_etag_valid && s_patterns_etag_size == size) {
            hash = s_patterns_etag_hash;
        } else {
            // FNV-1a over the whole manifest.  A fast sequential SD read, paid
            // only when the size changed or after a manifest upload - not on the
            // steady per-launch conditional GETs, which hit the size cache.
            hash = 2166136261u;
            char   chunk[1024];
            size_t n;
            while ((n = f.read(chunk, sizeof(chunk))) > 0) {
                for (size_t i = 0; i < n; i++) {
                    hash ^= (uint8_t)chunk[i];
                    hash *= 16777619u;
                }
            }
            s_patterns_etag_hash  = hash;
            s_patterns_etag_size  = size;
            s_patterns_etag_valid = true;
        }
        char buf[32];
        snprintf(buf, sizeof(buf), "\"%08x-%x\"", hash, (unsigned)size);
        etagOut = buf;
        return true;
    } catch (...) {
        return false;  // no manifest -> live listing, not cacheable
    }
}

void SandApi::streamDirJson(const char* folder, const char* ext, const JsonSink& emit) {
    std::string buf;
    bool        first = true;
    buf.reserve(kBufReserve);
    buf.push_back('[');
    try {
        // Lists one folder, non-recursive (see appendFilesJson).  Streamed via
        // `emit` so RAM stays bounded.
        FluidPath dir { folder, "sd" };
        appendFilesJson(dir, ext, buf, first, emit);
    } catch (...) {
        // Folder missing or SD not mounted -> emit the (possibly empty) array.
    }
    buf.push_back(']');
    emit(buf.data(), buf.size());
}

static bool s_sd_ok = false;

bool SandApi::checkSd() {
    std::error_code ec;
    FluidPath       root { "", "sd", ec };
    if (ec) {
        s_sd_ok = false;
        log_error("SD check: mount failed (" << ec.message() << ")");
        return false;
    }
    auto iter = stdfs::directory_iterator { root, ec };
    if (ec) {
        s_sd_ok = false;
        log_error("SD check: cannot read root directory (" << ec.message() << ")");
        return false;
    }
    s_sd_ok = true;
    log_info("SD check: OK");
    return true;
}

bool SandApi::sdOk() {
    return s_sd_ok;
}

std::string SandApi::timeJson() {
    char local[40] = {};
    Clock::localString(local, sizeof(local));
    std::string o = "{\"epoch\":";
    o += std::to_string(static_cast<long long>(Clock::now()));
    o += ",\"synced\":";
    o += Clock::isSet() ? "true" : "false";
    o += ",\"local\":";
    SandStatus::append_escaped(o, local);
    o += ",\"tz\":";
    SandStatus::append_escaped(o, Clock::tz());
    o += '}';
    return o;
}

std::string SandApi::settingsJson() {
    // App-relevant settings, returned as strings (the app casts numeric ones).
    static const char* const keys[] = {
        "THR/Feed",         "Sand/HomingMode",  "Sand/ThetaOffset", "Sand/HomeOnBoot",
        "LED/Effect",      "LED/Palette",      "LED/Color",             "LED/Color2",
        "LED/Brightness",  "LED/Speed",        "LED/Intensity",         "LED/Count",             "LED/Pin",               "LED/Order",            "LED/White",             "LED/RunEffect",         "LED/IdleEffect",        "LED/IdleTimeout",
        "LED/Direction",   "LED/Align",      "LED/BallSize",
        "LED/BallBg",      "LED/BallBright", "LED/BallBgBright",
        "Playlist/Mode",   "Playlist/Shuffle", "Playlist/PauseTime",    "Playlist/PauseFromStart",
        "Playlist/ClearPattern", "Playlist/ClearIn", "Playlist/ClearOut", "Playlist/ClearSpeed",
        "Playlist/AutoHome", "Playlist/Autostart",
        "Playlist/AutostartMode", "Playlist/AutostartShuffle", "Playlist/AutostartPause",
        "Playlist/AutostartPauseFromStart", "Playlist/AutostartClear",
        "Sands/Enabled",   "Sands/Slots",   "Sands/LedOff",   "Sands/FinishPattern",
        "Log/SD",
    };
    std::vector<std::pair<std::string, std::string>> kv;
    for (const char* k : keys) {
        if (const char* v = settingValue(k)) {
            kv.emplace_back(k, v);
        }
    }
    // Read-only, not a setting: how many $LED/Palette ids this firmware has
    // (WLED's palettes, which also recolor the color effects). Absent before
    // them, which is how the app knows to offer only the original eight.
    if (Leds* leds = Leds::instance()) {
        kv.emplace_back("LED/Palettes", std::to_string(LedPalettes::kCount));
        // $LED/Pin's picker: the GPIO driving the strip since boot, config.yaml's
        // data_pin (what -1 means), and every GPIO $LED/Pin accepts.
        kv.emplace_back("LED/PinActive", std::to_string(leds->pinGpio()));
        kv.emplace_back("LED/PinConfig", std::to_string(leds->configGpio()));
        kv.emplace_back("LED/Pins", leds->pinChoices());
    }
    return SandStatus::encode_object(kv);
}

Error SandApi::goTo(bool hasTheta, float theta, bool hasRho, float rho) {
    if (!Kinematics::ThetaRho::active()) {
        return Error::InvalidStatement;  // cartesian table: use goToXY (x=/y=)
    }
    if (!hasTheta && !hasRho) {
        return Error::InvalidValue;  // nothing to move
    }
    // Only when no pattern is running and the machine is homed.  (Alarm = unhomed
    // -> position is garbage; Run/Hold/Jog = busy.)
    if (!state_is(State::Idle)) {
        return Error::IdleError;
    }
    if (hasRho) {
        rho = rho < 0.0f ? 0.0f : (rho > 1.0f ? 1.0f : rho);  // rho is 0..1
    }
    float feed = static_cast<float>(Kinematics::ThetaRho::effectiveFeed());
    if (feed <= 0.0f) {
        feed = 1000.0f;  // fallback if $THR/Feed unset
    }
    // Deferred to the main loop so the jog is planned in the main task, never
    // concurrently with it from the web/command task.
    protocol_request_goto(hasTheta, theta, hasRho, rho, feed);
    return Error::Ok;
}

Error SandApi::goToXY(bool hasX, float x, bool hasY, float y) {
    if (Kinematics::ThetaRho::active()) {
        return Error::InvalidStatement;  // round table: use goTo (theta=/rho=)
    }
    if (!hasX && !hasY) {
        return Error::InvalidValue;  // nothing to move
    }
    if (!state_is(State::Idle)) {
        return Error::IdleError;
    }
    // Clamp to the machine envelope so a bad request parks at the edge instead
    // of grinding the gantry into a frame (soft limits would alarm instead).
    auto clampTravel = [](float v, size_t axis) {
        float lo = limitsMinPosition(axis), hi = limitsMaxPosition(axis);
        return v < lo ? lo : (v > hi ? hi : v);
    };
    if (hasX) {
        x = clampTravel(x, X_AXIS);
    }
    if (hasY) {
        y = clampTravel(y, Y_AXIS);
    }
    // G-code patterns carry their own feeds, so there is no base-feed setting
    // to borrow here; a fixed moderate rate serves the manual reposition (the
    // planner still caps it at the axis max_rate).
    protocol_request_goto(hasX, x, hasY, y, 1000.0f);
    return Error::Ok;
}

int SandApi::applyLed(const std::string& kv, Channel& out) {
    Leds* leds = Leds::instance();
    if (!leds) {
        log_error_to(out, "leds not configured");
        return static_cast<int>(Error::InvalidStatement);
    }
    Error first = Error::Ok;
    size_t i    = 0;
    while (i < kv.size()) {
        // tokens separated by space, tab, comma or &
        size_t b = kv.find_first_not_of(" \t,&", i);
        if (b == std::string::npos) {
            break;
        }
        size_t e     = kv.find_first_of(" \t,&", b);
        std::string token = kv.substr(b, e == std::string::npos ? std::string::npos : e - b);
        i             = e == std::string::npos ? kv.size() : e + 1;

        size_t eq = token.find('=');
        if (eq == std::string::npos) {
            log_error_to(out, "bad token (need key=value): " << token);
            if (first == Error::Ok) {
                first = Error::InvalidValue;
            }
            continue;
        }
        std::string key = token.substr(0, eq);
        std::string val = token.substr(eq + 1);
        Error err       = leds->setLive(key, val);
        if (err != Error::Ok && first == Error::Ok) {
            first = err;
            log_error_to(out, "rejected " << key << "=" << val);
        }
    }
    return static_cast<int>(first);
}
