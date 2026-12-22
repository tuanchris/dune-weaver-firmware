// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

/*
  Pure JSON model for the sand-table status API, separated from machine
  state and channel I/O so it can be unit-tested natively.  SandApi.cpp
  gathers live state into a Data struct and writes encode(Data) to the
  requesting channel; the same JSON is served over serial, the
  websocket, and the existing /command HTTP endpoint.

  The document is a compact single-line JSON object, e.g.

    {"state":"Run","kinematics":"ThetaRho","theta":1.2340,"rho":0.5000,
     "feed":100,"feed_override":110,"running":true,
     "file":"/sd/star.thr","progress":0.425,"elapsed":312,
     "playlist":{"active":true,"index":2,"total":10,"name":"evening",
                 "clearing":false,"quiet":false},
     "led":{"effect":"rainbow","brightness":40}}

  On a cartesian table (kinematics "CoreXY"/"Cartesian", G-code patterns)
  the position fields are "x"/"y" in mm instead of "theta"/"rho".
*/

#include <string>
#include <vector>
#include <utility>

namespace SandStatus {

    struct Data {
        const char* state = "Unknown";  // GRBL state name

        // Active kinematics name ("ThetaRho", "CoreXY", "Cartesian", ...);
        // omitted if null.  Tells the client which coordinate model the
        // position fields use, and that pattern files are .thr (ThetaRho
        // translates them) vs plain G-code (everything else).
        const char* kinematics = nullptr;

        // Machine position, cartesian X/Y as the kinematics defines them.
        // ThetaRho (cartesian=false): emitted as "theta" (radians) and "rho"
        // (0..1).  Cartesian/CoreXY (cartesian=true): emitted as "x"/"y" in mm.
        bool  cartesian = false;
        float theta = 0.0f;  // cartesian X (theta rad, or x mm)
        float rho   = 0.0f;  // cartesian Y (rho 0..1, or y mm)

        // $THR/Feed programmed rate, motor mm/min.  ThetaRho only: on a
        // cartesian table each G-code file carries its own F words, so feed
        // stays 0 and speed control is feed_override.
        float feed  = 0.0f;
        int   feed_override = 100;  // live feed-rate override, percent (sys.f_override)

        bool        running  = false;  // a file job is active
        std::string file;              // current job file, empty if none
        float       progress = -1.0f;  // 0..1 fraction, or <0 if unknown

        // Wall-clock seconds since the current pattern started drawing, or <0 if
        // nothing is running.  Pairs with progress for a client-side ETA:
        //   remaining = elapsed * (1 - progress) / progress
        //   finish    = <client's own clock>-now + remaining
        // Monotonic (esp_timer), so it is immune to the device's timezone/RTC.
        // It stands still through a mid-pattern hold (HoldClock, v0.2.9+), as does
        // progress, so the client must gate ETA on state == "Run" and progress above a small
        // floor (~0.03) to avoid the divide-by-near-zero blow-up early on.
        long elapsed = -1;

        bool        playlist_active   = false;
        int         playlist_index    = 0;  // 0-based
        int         playlist_total    = 0;
        int         playlist_pause_remaining = -1;  // seconds left in between-patterns pause; -1 if not pausing
        int         playlist_pause_total     = -1;  // full duration of that pause, seconds; -1 if not pausing
        std::string playlist_name;
        std::string playlist_next;  // resolved upcoming pattern (honors shuffle); "" = unknown (end of pass)
        std::string playlist_last;  // most recently completed pattern in this run = what's drawn on the table; "" = none yet
        bool        playlist_clearing = false;
        bool        quiet             = false;  // Still Sands active

        bool        has_led        = false;
        const char* led_effect     = "off";    // $LED/Effect: what the user chose
        const char* led_active     = nullptr;  // what the strip is really showing; null = same as led_effect
        const char* led_override   = nullptr;  // why they differ: "idle"|"run"|"quiet"|"timeout"; omitted if null
        int         led_brightness = 0;
        bool        led_rgbw       = false;    // color_order has a W slot (SK6812 RGBW etc.)

        bool has_sd = false;  // SD configured; sd_ok omitted from JSON otherwise
        bool sd_ok  = false;  // boot-time readability check result

        const char* last_reset = nullptr;  // reset-reason name, e.g. "panic"; omitted if null
        long        uptime     = -1;       // seconds since boot; omitted if <0

        // Heap health, all bytes, omitted if <0.  heap_largest (largest free
        // block) is the fragmentation fingerprint: total staying flat while
        // largest decays predicts an OOM panic hours ahead.
        long heap         = -1;
        long heap_min     = -1;
        long heap_largest = -1;

        // Double frees the heap guard skipped since boot (CrashRecord); omitted
        // if <1.  Each one is a reboot that did not happen, logged in /sand_log.
        long double_frees = -1;

        const char* fw = nullptr;  // firmware version (git_info); omitted if null.
        // Lets the app decide when to offer an update and verify one took.

        const char* mcu = nullptr;  // build target ("esp32"|"esp32s3"); omitted if null.
        // Lets the app pick the matching MCU-prefixed release image for OTA —
        // the image's chip-ID check only fires at the very END of a flash
        // (Update.end), so without this a client cannot tell an S3 apart from
        // an ESP32 until a whole wrong-image upload has been rejected.

        // Stable device identity, so clients can dedupe a table across
        // discovery paths (mDNS vs manual IP) and across DHCP changes.
        const char* mac      = nullptr;  // STA MAC "aa:bb:cc:dd:ee:ff"; omitted if null
        const char* hostname = nullptr;  // network hostname (e.g. "DWMP"); omitted if null
    };

    // Append s to out as a JSON string literal, escaping as needed.
    void append_escaped(std::string& out, const char* s);

    // Compact single-line JSON object for the status.
    std::string encode(const Data& d);

    // JSON object of string key/value pairs, e.g. {"THR/Feed":"100"}.
    std::string encode_object(const std::vector<std::pair<std::string, std::string>>& items);

    // Percent from an InputFile progress string ("SD:<pct>,<path>");
    // returns -1 when the string is empty or not a percent report.
    float parse_sd_percent(const std::string& progress);

    // Percent of a running file whose MOTION has been executed, as opposed to
    // the raw read position.  The file reader runs ahead of the table by the
    // moves still queued in the planner, so a naive bytes-read/size jumps to a
    // large value and freezes at the start of a small file (e.g. ~8% on a
    // 181-line pattern).  Subtracting the queued look-ahead (estimated as
    // queued_blocks * average bytes per line) makes progress start near 0 and
    // track the table, matching the host's coordinate-based progress.
    // Clamped to [0,100]; returns 0 when size is 0.
    float executed_percent(size_t position, size_t size, size_t lines_read, size_t queued_blocks);
}
