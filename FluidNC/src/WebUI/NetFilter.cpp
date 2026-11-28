// Copyright (c) 2026 Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.
//
// The IDF netif glue hands every station frame to esp_netif_receive() through
// a callback registered with esp_wifi_internal_reg_rxcb().  We register our
// own in its place: a frame the policy drops gives its WiFi RX buffer back at
// once (esp_wifi_internal_free_rx_buffer) instead of pinning it in the lwIP
// queue and provoking a reply; everything else goes to esp_netif_receive()
// exactly as the glue would.  Runs in the WiFi driver task.  AP side untouched.

#include "NetFilter.h"
#include "src/NetFilterPolicy.h"
#include "src/Settings.h"
#include "src/Logging.h"

#include <esp_netif.h>
#include <esp_private/wifi.h>
#include <esp_timer.h>
#include <strings.h>
#include <WiFi.h>
#include <lwip/etharp.h>
#include <lwip/netif.h>
#include <lwip/tcpip.h>
#include <esp_wifi.h>
#include "src/Machine/MachineConfig.h"  // state_is
#include "src/HeapReserve.h"

namespace WebUI {
    namespace {
        esp_netif_t*             s_sta     = nullptr;
        EnumSetting*             s_setting = nullptr;  // $Net/Filter, NVS, default ON
        NetFilterPolicy::Limiter s_lim;
        volatile uint32_t        s_rxFrames    = 0;  // every station frame, for the liveness watchdog
        volatile uint32_t        s_emergDrops  = 0;
        volatile uint32_t        s_deafUntilMs = 0;  // $Test/RxDeaf (test builds only)

        // Below this much free heap, only frames that help the heap recover get in.
        constexpr uint32_t kEmergencyFree = 12000;

        esp_err_t staRx(void* buffer, uint16_t len, void* eb) {
#ifdef DW_TEST_HOOKS
            if (s_deafUntilMs && int32_t(s_deafUntilMs - millis()) > 0) {
                esp_wifi_internal_free_rx_buffer(eb);  // simulated dead link: not even counted
                return ESP_OK;
            }
#endif
            s_rxFrames = s_rxFrames + 1;
            if (s_setting && s_setting->get()) {
                auto f = static_cast<const uint8_t*>(buffer);
                if (xPortGetFreeHeapSize() < kEmergencyFree || dw_heap_emergency()) {
                    if (!NetFilterPolicy::essential(f, len)) {
                        s_emergDrops = s_emergDrops + 1;
                        esp_wifi_internal_free_rx_buffer(eb);
                        return ESP_OK;
                    }
                } else if (!s_lim.allow(NetFilterPolicy::classify(f, len), uint32_t(esp_timer_get_time() / 1000))) {
                    esp_wifi_internal_free_rx_buffer(eb);
                    return ESP_OK;
                }
            }
            return esp_netif_receive(s_sta, buffer, len, eb);
        }

        Error filterStats(const char*, AuthenticationLevel, Channel& out) {
            LogStream msg(out, MsgLevelInfo, "[MSG:INFO: ");
            msg << "Net/Filter " << (s_setting && s_setting->get() ? "ON" : "OFF") << " passed/dropped";
            for (int c = NetFilterPolicy::Ping; c < NetFilterPolicy::kClasses; ++c) {
                msg << " " << NetFilterPolicy::name(NetFilterPolicy::Class(c)) << "=" << s_lim.passed[c] << "/" << s_lim.dropped[c];
            }
            msg << " emergency_dropped=" << s_emergDrops << " rx_frames=" << s_rxFrames << " alloc_failures=" << dw_heap_alloc_failures();
            return Error::Ok;
        }
#ifdef DW_TEST_HOOKS
        Error testRxDeaf(const char* value, AuthenticationLevel, Channel&) {
            uint32_t ms   = value ? uint32_t(atoi(value)) : 0;
            s_deafUntilMs = ms ? millis() + ms : 0;
            return Error::Ok;
        }
#endif
    }

    // Runtime registration, like the other WebUI commands: a static UserCommand
    // in this file was constructed before Command::List and silently lost.
    void NetFilter::init() {
        s_setting = new EnumSetting("WiFi RX filter", WEBSET, WA, NULL, "Net/Filter", 1, &onoffOptions);
        new UserCommand(NULL, "Net/FilterStats", filterStats, nullptr, WG, false);
#ifdef DW_TEST_HOOKS
        new UserCommand(NULL, "Test/RxDeaf", testRxDeaf, nullptr, WG, false);
#endif
    }

    // Installed on every connect, filter on or off: with the filter off it only
    // counts frames (for poll()) and forwards them exactly as the glue would.
    void NetFilter::install() {
        s_sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (s_sta) {
            esp_wifi_internal_reg_rxcb(WIFI_IF_STA, staRx);
        }
    }

    // Liveness watchdog.  At zero heap the WiFi driver can lose its own timers
    // ("wifi:fail to alloc timer") and the link dies SILENTLY: no disconnect
    // event, WiFi.status() still connected, nothing ever retries -- the table
    // stays off the LAN until a power cycle (DWMP 2026-11-28, 3 s at zero heap).
    // A quiet LAN can send us nothing for minutes, so silence alone proves
    // nothing: after 60 s without a frame we ARP the gateway, and only if that
    // brings no frame either do we reconnect, then restart.
    namespace {
        void arpGateway(void*) {
            for (struct netif* n = netif_list; n; n = n->next) {
                // Ethernet-type interfaces only: etharp asserts on loopback (no MAC).
                if (netif_is_up(n) && (n->flags & NETIF_FLAG_ETHARP) && n->hwaddr_len == ETH_HWADDR_LEN &&
                    !ip4_addr_isany_val(*netif_ip4_gw(n))) {
                    etharp_request(n, netif_ip4_gw(n));
                }
            }
        }
    }
    void NetFilter::poll() {
        static uint32_t seen = 0, lastRx = 0, stageAt = 0;
        static int      stage = 0;  // 0 ok, 1 probed, 2 reconnected
        uint32_t        now   = millis();
        uint32_t        rx    = s_rxFrames;
        if (WiFi.status() != WL_CONNECTED) {
            lastRx = now;  // silence only counts while connected; the stage is
            return;        // kept, so our own reconnect cannot reset the escalation
        }
        // The boot connection completes before WiFi.onEvent() is registered, so
        // the hook installs itself here; GOT_IP re-installs it on reconnects.
        if (!s_sta) {
            install();
            lastRx = now;
            return;
        }
        if (rx != seen) {
            seen   = rx;
            lastRx = now;
            stage  = 0;
            return;
        }
        if (stage == 0 && now - lastRx > 60000) {
            // Re-install first: if the IDF glue re-registered its own hook (it
            // does on station start), our counter froze while traffic flowed.
            install();
            tcpip_callback(arpGateway, nullptr);
            stage   = 1;
            stageAt = now;
        } else if (stage == 1 && now - stageAt > 10000) {
            log_warn("WiFi: no frames for " << (now - lastRx) / 1000 << " s while connected; reconnecting");
            esp_wifi_disconnect();
            esp_wifi_connect();
            stage   = 2;
            stageAt = now;
        } else if (stage == 2 && now - stageAt > 60000 && !state_is(State::Homing)) {
            log_error("WiFi: link still dead after a reconnect; restarting");
            delay(200);
            esp_restart();
        }
    }
}
