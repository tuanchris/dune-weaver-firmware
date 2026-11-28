// Copyright (c) 2026 Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
//
// Per-frame policy for the WiFi station RX filter (WebUI/NetFilter.cpp).
// Std-only so it is unit-testable.  Every frame the driver hands up pins a
// WiFi RX buffer (+ lwIP pbufs, + whatever reply it provokes) until processed,
// so traffic the table never needs is rate-limited BEFORE lwIP sees it.  Costs
// measured on DWMP v0.2.9, 5 s bursts mid-pattern (2026-11-28):
//   ping 1400 B @500/s       7-8 KB (the echo replies)
//   TCP connects :80 @100/s  ~6 KB, held ~6 min
//   UDP to closed ports      1-3 KB
//   TCP to closed ports, broadcast, foreign mDNS, SSDP: ~0
// Everything not named here passes untouched: ARP, IPv6, every TCP segment
// that is not a fresh inbound SYN, DHCP/DNS/NTP/mDNS.
#pragma once

#include <cstddef>
#include <cstdint>

namespace NetFilterPolicy {

    enum Class : uint8_t {
        Pass,      // never limited
        Ping,      // ICMP echo request
        SynIn,     // new inbound TCP connection to a port we serve (80 web, 23 telnet)
        UdpOther,  // UDP that is not DHCP/DNS/NTP/mDNS
        Frag,      // IPv4 fragment: reassembly holds every piece until complete
        kClasses
    };

    inline const char* name(Class c) {
        static const char* const names[kClasses] = { "pass", "ping", "syn", "udp", "frag" };
        return c < kClasses ? names[c] : "?";
    }

    inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

    // Classify one Ethernet II frame as the WiFi driver delivers it.
    inline Class classify(const uint8_t* f, size_t len) {
        if (len < 14 + 20 || be16(f + 12) != 0x0800) {
            return Pass;  // runt, ARP, IPv6, ...
        }
        const uint8_t* ip  = f + 14;
        size_t         ihl = size_t(ip[0] & 0x0f) * 4;
        if ((ip[0] >> 4) != 4 || ihl < 20 || len < 14 + ihl) {
            return Pass;  // malformed: lwIP drops it for free
        }
        if (be16(ip + 6) & 0x3fff) {
            return Frag;  // MF set or a non-zero offset
        }
        const uint8_t* l4  = ip + ihl;
        size_t         l4n = len - 14 - ihl;
        switch (ip[9]) {
            case 1:  // ICMP
                return (l4n >= 1 && l4[0] == 8) ? Ping : Pass;
            case 6: {  // TCP
                if (l4n < 14) {
                    return Pass;
                }
                uint16_t dport = be16(l4 + 2);
                uint8_t  flags = l4[13];
                bool     syn   = (flags & 0x02) && !(flags & 0x10);  // SYN without ACK
                return (syn && (dport == 80 || dport == 23)) ? SynIn : Pass;
            }
            case 17: {  // UDP
                if (l4n < 4) {
                    return Pass;
                }
                uint16_t sport = be16(l4), dport = be16(l4 + 2);
                bool     known = sport == 53 || sport == 67 || sport == 123 || sport == 5353 || dport == 68 || dport == 5353;
                return known ? Pass : UdpOther;
            }
            default:
                return Pass;
        }
    }

    // Emergency admission (heap nearly gone, or an allocation just failed):
    // only frames that help the heap RECOVER get in -- ARP, segments of
    // established TCP connections (their ACKs free our send buffers; anything
    // dropped is retransmitted), and DHCP/DNS/NTP replies.  Everything else,
    // new connections, pings, mDNS, broadcast, IPv6, is dropped on arrival.
    inline bool essential(const uint8_t* f, size_t len) {
        if (len < 14) {
            return false;
        }
        uint16_t type = be16(f + 12);
        if (type == 0x0806) {
            return true;  // ARP
        }
        if (type != 0x0800 || len < 14 + 20) {
            return false;
        }
        const uint8_t* ip  = f + 14;
        size_t         ihl = size_t(ip[0] & 0x0f) * 4;
        if ((ip[0] >> 4) != 4 || ihl < 20 || len < 14 + ihl + 4 || (be16(ip + 6) & 0x3fff)) {
            return false;
        }
        const uint8_t* l4 = ip + ihl;
        if (ip[9] == 6) {
            return len >= 14 + ihl + 14 && !((l4[13] & 0x02) && !(l4[13] & 0x10));  // not a fresh SYN
        }
        if (ip[9] == 17) {
            uint16_t sport = be16(l4), dport = be16(l4 + 2);
            return dport == 68 || sport == 53 || sport == 123;
        }
        return false;
    }

    // Token buckets, one per limited class.  allow() is called from the single
    // WiFi driver task, so no locking.
    struct Limiter {
        // per second, burst
        static constexpr uint32_t kRate[kClasses]  = { 0, 10, 30, 50, 20 };
        static constexpr uint32_t kBurst[kClasses] = { 0, 20, 30, 50, 20 };

        uint32_t milli[kClasses]   = {};  // tokens x 1000
        uint32_t last_ms[kClasses] = {};
        bool     primed[kClasses]  = {};
        uint32_t passed[kClasses]  = {};
        uint32_t dropped[kClasses] = {};

        bool allow(Class c, uint32_t now_ms) {
            if (c == Pass || c >= kClasses) {
                return true;
            }
            uint32_t cap = kBurst[c] * 1000;
            if (!primed[c]) {
                primed[c] = true;
                milli[c]  = cap;
            } else {
                uint64_t refill = uint64_t(now_ms - last_ms[c]) * kRate[c];
                milli[c]        = refill >= cap - milli[c] ? cap : milli[c] + uint32_t(refill);
            }
            last_ms[c] = now_ms;
            if (milli[c] >= 1000) {
                milli[c] -= 1000;
                ++passed[c];
                return true;
            }
            ++dropped[c];
            return false;
        }
    };

}
