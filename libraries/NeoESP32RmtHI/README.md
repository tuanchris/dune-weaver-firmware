# NeoESP32RmtHI (vendored from WLED)

The LED strip's RMT driver. WLED's `lib/NeoESP32RmtHI` at WLED commit
`ca5debef` (imported there by PR #4890, 2025-09), by Will M. Miles, part of
Makuna/NeoPixelBus, LGPL-3.0-or-later (see the file headers).

## Why

The stock IDF RMT driver refills the channel from an ordinary interrupt
(level 1-3).  FreeRTOS critical sections, other ISRs and the WiFi driver hold
those off; when a refill comes late the RMT replays stale items mid-frame and
the strip shows wrong colors or white flashes.  WLED hit exactly this when
0.15 moved to Arduino core 2.x / IDF 4.4 (WLED issue #4389) and fixed it with
this driver: the refill runs at a high interrupt level that nothing on the
core masks.

- ESP32 (`CONFIG_BTDM_CTRL_HLI=1` in Arduino 2.0.x): registers with the
  Bluetooth controller's level-4 interrupt dispatcher (`hli_intr_register`,
  CPU interrupt 25).  The `.S` bridge assembles to nothing.
- ESP32-S3: binds the RMT source to the level-5 CPU interrupt 26 by hand; the
  `.S` file is that level-5 vector (`xt_highint5`).

The interrupt is bound to the core that calls `Install()`.  Everything it
runs is IRAM and touches only DRAM, the RMT registers and RMT memory.  It
cannot be mixed with the IDF RMT driver on any other channel.

## Changes from WLED

- `NeoEsp32RmtHI.h` replaces `include/NeoEsp32RmtHIMethod.h`: the
  `NeoEsp32RmtHiMethodDriver` API only, without the NeoPixelBus method
  templates, so NeoPixelBus is not a dependency.
- `NeoEsp32RmtHIMethod.cpp` includes that header instead.  Otherwise both
  source files are byte-for-byte WLED's.
