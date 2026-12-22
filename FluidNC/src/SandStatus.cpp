// Copyright (c) 2026 - FluidNC
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "SandStatus.h"

#include <cstdio>
#include <cstdlib>

namespace SandStatus {
    namespace {
        // Append a float with the given precision, no trailing junk.
        void append_float(std::string& out, float v, int prec) {
            char buf[24];
            snprintf(buf, sizeof(buf), "%.*f", prec, v);
            out += buf;
        }

        void append_int(std::string& out, int v) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", v);
            out += buf;
        }

        void member_str(std::string& out, const char* key, const char* value) {
            out += '"';
            out += key;
            out += "\":";
            append_escaped(out, value);
        }
    }

    void append_escaped(std::string& out, const char* s) {
        out += '"';
        for (; *s; ++s) {
            char c = *s;
            switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20) {
                        char u[8];
                        snprintf(u, sizeof(u), "\\u%04x", c);
                        out += u;
                    } else {
                        out += c;
                    }
                    break;
            }
        }
        out += '"';
    }

    std::string encode(const Data& d) {
        std::string o;
        o.reserve(256);
        o += '{';

        member_str(o, "state", d.state);
        if (d.kinematics) {
            o += ',';
            member_str(o, "kinematics", d.kinematics);
        }
        // Position under the names the kinematics defines: theta/rho for the
        // round tables, x/y mm for a cartesian (CoreXY) gantry.
        if (d.cartesian) {
            o += ",\"x\":";
            append_float(o, d.theta, 3);
            o += ",\"y\":";
            append_float(o, d.rho, 3);
        } else {
            o += ",\"theta\":";
            append_float(o, d.theta, 4);
            o += ",\"rho\":";
            append_float(o, d.rho, 4);
        }
        o += ",\"feed\":";
        append_float(o, d.feed, 0);
        o += ",\"feed_override\":";
        append_int(o, d.feed_override);
        o += ",\"running\":";
        o += d.running ? "true" : "false";
        o += ",\"file\":";
        append_escaped(o, d.file.c_str());
        o += ",\"progress\":";
        // 0..1 fraction; <0 means unknown, emitted as a clean "-1" sentinel.
        if (d.progress < 0.0f) {
            o += "-1";
        } else {
            append_float(o, d.progress, 3);
        }
        o += ",\"elapsed\":";
        // Seconds since the pattern started; <0 (nothing running) => "-1", mirroring
        // progress.  Paired with progress, the client derives the ETA.
        append_int(o, d.elapsed < 0 ? -1 : static_cast<int>(d.elapsed));

        o += ",\"playlist\":{";
        o += "\"active\":";
        o += d.playlist_active ? "true" : "false";
        o += ",\"index\":";
        append_int(o, d.playlist_index);
        o += ",\"total\":";
        append_int(o, d.playlist_total);
        o += ',';
        member_str(o, "name", d.playlist_name.c_str());
        o += ',';
        member_str(o, "next", d.playlist_next.c_str());  // truthful "up next" (shuffle-aware); "" = unknown
        o += ',';
        member_str(o, "last", d.playlist_last.c_str());  // just-finished pattern = what's on the table now; "" = none yet
        o += ",\"clearing\":";
        o += d.playlist_clearing ? "true" : "false";
        o += ",\"quiet\":";
        o += d.quiet ? "true" : "false";
        o += ",\"pause_remaining\":";
        append_int(o, d.playlist_pause_remaining);  // seconds; -1 when not pausing
        o += ",\"pause_total\":";
        append_int(o, d.playlist_pause_total);  // seconds; bar fill = (total-remaining)/total
        o += '}';

        if (d.has_led) {
            o += ",\"led\":{";
            member_str(o, "effect", d.led_effect);
            // "active" is what the strip is showing right now.  It differs from
            // "effect" whenever a state hook, Still Sands or $LED/IdleTimeout is overriding the
            // user's choice, and "override" says which -- a client that reads
            // only "effect" will tell the user the LEDs are on while a
            // $LED/IdleEffect=off table sits dark.
            o += ',';
            member_str(o, "active", d.led_active && *d.led_active ? d.led_active : d.led_effect);
            if (d.led_override && *d.led_override) {
                o += ',';
                member_str(o, "override", d.led_override);
            }
            o += ",\"brightness\":";
            append_int(o, d.led_brightness);
            // 4-byte (RGBW) strip: $LED/White applies, so the app can show the
            // white-mode picker only where it does something.
            o += ",\"rgbw\":";
            o += d.led_rgbw ? "true" : "false";
            o += '}';
        }

        if (d.has_sd) {
            o += ",\"sd_ok\":";
            o += d.sd_ok ? "true" : "false";
        }
        if (d.last_reset && *d.last_reset) {
            o += ',';
            member_str(o, "last_reset", d.last_reset);
        }
        if (d.uptime >= 0) {
            o += ",\"uptime\":";
            append_int(o, static_cast<int>(d.uptime));
        }
        if (d.heap >= 0) {
            o += ",\"heap\":";
            append_int(o, static_cast<int>(d.heap));
        }
        if (d.heap_min >= 0) {
            o += ",\"heap_min\":";
            append_int(o, static_cast<int>(d.heap_min));
        }
        if (d.heap_largest >= 0) {
            o += ",\"heap_largest\":";
            append_int(o, static_cast<int>(d.heap_largest));
        }
        if (d.double_frees > 0) {
            o += ",\"double_frees\":";
            append_int(o, static_cast<int>(d.double_frees));
        }
        if (d.fw && *d.fw) {
            o += ',';
            member_str(o, "fw", d.fw);
        }
        if (d.mcu && *d.mcu) {
            o += ',';
            member_str(o, "mcu", d.mcu);
        }
        if (d.mac && *d.mac) {
            o += ',';
            member_str(o, "mac", d.mac);
        }
        if (d.hostname && *d.hostname) {
            o += ',';
            member_str(o, "hostname", d.hostname);
        }

        o += '}';
        return o;
    }

    std::string encode_object(const std::vector<std::pair<std::string, std::string>>& items) {
        std::string o;
        o += '{';
        for (size_t i = 0; i < items.size(); i++) {
            if (i) {
                o += ',';
            }
            append_escaped(o, items[i].first.c_str());
            o += ':';
            append_escaped(o, items[i].second.c_str());
        }
        o += '}';
        return o;
    }

    float executed_percent(size_t position, size_t size, size_t lines_read, size_t queued_blocks) {
        if (size == 0) {
            return 0.0f;
        }
        float pos      = static_cast<float>(position);
        float avg_line = lines_read ? pos / static_cast<float>(lines_read) : 0.0f;
        float inflight = static_cast<float>(queued_blocks) * avg_line;
        float executed = pos > inflight ? pos - inflight : 0.0f;
        float pct      = executed * 100.0f / static_cast<float>(size);
        if (pct < 0.0f) {
            return 0.0f;
        }
        if (pct > 100.0f) {
            return 100.0f;
        }
        return pct;
    }

    float parse_sd_percent(const std::string& progress) {
        // "SD:<percent>,<path>"; anything else (e.g. "SD: name: Sent" or
        // "") has no parseable percent.
        if (progress.rfind("SD:", 0) != 0) {
            return -1.0f;
        }
        const char* p = progress.c_str() + 3;
        if (*p < '0' || *p > '9') {
            return -1.0f;
        }
        char* end = nullptr;
        float v   = strtof(p, &end);
        if (end == p) {
            return -1.0f;
        }
        return v;
    }
}
