// Copyright (c) 2026 Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

namespace WebUI {
    // WiFi station RX hook (policy: src/NetFilterPolicy.h).  $Net/Filter (NVS,
    // default ON) rate-limits costly traffic and, under heap emergency, admits
    // only frames that help the heap recover; $Net/FilterStats reports counts.
    namespace NetFilter {
        // (Re)install the RX hook if the filter is on.  Call after the station
        // starts or reconnects: the IDF netif glue re-registers its own hook then.
        void install();
        // Register $Net/Filter + $Net/FilterStats (once, with the WebUI settings).
        void init();
        // Liveness watchdog for a silently dead station link; call from the WiFi poll.
        void poll();
    }
}
