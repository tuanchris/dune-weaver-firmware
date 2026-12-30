# CLAUDE.md

Project guidance for working in this repo.

## What this is

A fork of **FluidNC v3.9.5** that turns a **single MKS-DLC32 (ESP32) board** into the
whole brain of a **Dune Weaver sand table** — no Raspberry Pi, no WLED. The host's
features (ThetaRho kinematics, `.thr` playback, playlists, LEDs, scheduler/quiet
hours, JSON API) are ported into firmware. Work happens on branch **`thr-kinematics`**
(base v3.9.5). Roadmap/porting notes: `PORTING.md`.

The table is **headless**: it exposes an HTTP API and holds no web UI. Clients (a
future iOS/Android/web app, scripts) drive it over HTTP.

## Hardware (active test board)

**Dune Weaver Mini Pro** on **MKS-DLC32 V2.1**, plain **stepstick** drivers (so no
Trinamic/StallGuard). On the LAN at **`DWMP.local` / 192.168.68.128** (DHCP moves it;
prefer the IP but confirm it — the `usbserial-NNNN` number names the USB *port*, so
`$I` over serial is the only reliable way to tell which table you are about to flash;
mDNS is flaky here), USB serial **`/dev/cu.usbserial-8320` @ 115200**. The hostname
is **`$Hostname` (NVS) if the table has been renamed, else `hostname: DWMP` from
config.yaml** — that top-level key is the table's *factory* name, i.e. the default
the setting falls back to (empty/absent → the per-board `duneweaver-<mac4>`, never a
flat `duneweaver`: identical names collide on mDNS and read as one table in the app).
The fallback hotspot SSID is per-board the same way (`DuneWeaver-<MAC4>`). (A second
table exists: the **DWG "Desert Compass"**.)

- Kinematics **ThetaRho**: theta 50 mm/rev, rho 20 mm, coupling 0.195.
- Homing = **limit switches** (X/theta neg `gpio.36`, Y/rho neg `gpio.35`); X homes
  positive, Y homes negative; `soft_limits: false`. **Auto-homes on boot**
  (`macros: startup_line0: $Sand/Home` — the mode-aware home that honors
  `$Sand/HomingMode` + `$Sand/ThetaOffset`, preferred over raw `$H` which always
  does sensor homing; `after_homing` re-centers to 0,0). Crash/sensorless homing
  is **not** implemented. `$Sand/HomeOnBoot=OFF` (NVS, default ON) skips a homing
  startup line; ON homes at boot even with none (`protocol_run_startup_lines`).
- **Boot behavior is a contract with First Weave** (the website's setup wizard,
  `dune-weaver-website` `installer/pages/fluidnc/setup/SetupWizard.tsx`). It
  strips `startup_line0` during setup and restarts the board after every config
  write, starting at step 5, before directions or homing have been checked. It
  sends `$Sand/HomeOnBoot=OFF` before that first restart and the user's choice at
  its Startup step. Before tagging a change to what the board does at boot
  (homing, auto-play, startup lines, a new NVS default), run First Weave on a
  fresh install through step 5 and the homing steps. v0.3.3's default (home at
  boot with no startup line) homed unchecked tables at step 5 (`ALARM:9`, then
  "Could not upload!") until the wizard sent the setting.
  First Weave's config homes **both** axes positive with the switches still on
  `limit_neg_pin` (the Y sensor sits at full extension), so upstream's PrePulloff
  (side picked by which pin reads active) drove an already-made switch further in,
  rho into its hard stop. The DW fork backs off against the homing direction
  (`Machine/HomingNudge.h`, unit-tested) by 2 x `pulloff_mm`, once, then alarms.
- **LEDs**: 49 WS2812, color order **RGB**. Data goes on `gpio.18`, on the EXP2
  header, and the strip's 12 V and GND on a 12/24V connector (owner, 2026-12-23).
  **Not `gpio.32`**, the S pin of the J18 TTL header, where the configs and guides
  put it from 2026-11-28 to then: that net is also the gate of the spindle MOSFET,
  and strips on it flashed whole bit-shifted frames whichever driver ran (stock IDF
  or WLED's). Two tables stopped when the wire left J18, both for `gpio.25` on EXP1.
  Tables wired to J18 keep working with `gpio.32`; `$LED/Pin` moves a strip without
  a config edit, and this test board is still on J18. RMT is driven the way WLED
  drives it: WLED's high-priority-interrupt driver vendored in
  `libraries/NeoESP32RmtHI` (its README says why: the stock IDF driver's level-1
  refill ISR ran late and flickered, WLED issue #4389) and
  WLED's WS281x timing (400/850 + 800/450 ns, 300 µs reset), on the top
  TX-capable channel with 1 memory block. (`uart1` was removed to free gpio.18.)
  `num_leds` in config.yaml is only the **default** of the NVS
  `$LED/Count` (the app sets the count there; it resizes on the next frame), so
  editing the file does nothing on a table whose count was set — same shape as
  `hostname`/`$Hostname`. `data_pin` is the factory pin of the NVS `$LED/Pin`
  (read at boot; its own `Pin`, never swapped into `_data_pin`, so `$CD` keeps the
  factory pin; only free, non-strapping output GPIOs, listed as `LED/Pins` in
  `/sand_settings`). `color_order` is likewise only the default of the NVS
  `$LED/Order` (the app's Settings › LED strip picker; swapped on the next frame,
  reallocating the wire buffer for 3 <-> 4 bytes/pixel), and both `num_leds` and
  `color_order` are hidden from runtime `$/leds/...` writes, which skipped the
  resize. RGBW strips (SK6812) are supported: a 4-letter order
  (e.g. `GRBW`) switches the bus to 4 bytes/pixel and `$LED/White`
  (WLED's auto-white modes, std-only `LedWhite.h`) derives W from each pixel's RGB.
  The mobile app animates its LED previews with a line-for-line TypeScript port of
  `Leds::renderEffect` (`dune-weaver-mobile/src/lib/ledSim.ts`): changing an effect here
  means changing it there. **Palettes follow WLED's model** (68: ours + WLED v0.15's):
  `default` (old name `rainbow`, still accepted) keeps each effect's own colors, any
  other palette recolors every effect but static/pride/police/ball (`Leds::fxColor`
  replaces Color on the color effects). The tables are generated for both sides by
  `tools/gen_led_palettes.py` (`FluidNC/src/LedPalettes.h` + the app's
  `src/lib/ledPalettes.ts`) — edit the script, never the outputs. Ids are NVS-persisted:
  append only.
- **Most effects are ported from WLED v0.15.3** (`FluidNC/src/WledFx/`), on top of our own 39
  (`kOwnNames` in `Leds.cpp`, ids 0..38). `WledFx.{h,cpp}` is a std-only compatibility layer
  (WLED's Segment API + FastLED lib8tion/noise/color helpers, with WLED's macros) so each
  effect in `fx_*.cpp` is near-verbatim WLED; `WledFxRunner` owns its buffer/state and maps a
  2D effect's 16x16 matrix onto the strip's outline (ring = inscribed circle, rectangle =
  border, both from 12 o'clock clockwise). The app runs the **same effects line for line**
  (`dune-weaver-mobile/src/lib/wledfx/shim.ts`, `runner.ts`, `fx_*.ts`), and
  **`python3 tools/fx_parity.py --fx <WLED FX.cpp>` must report every effect matching
  byte-for-byte** (it also runs the C++ under ASan/UBSan on the host) — run it after touching
  the layer or any effect, and again with `--leds 400` ($LED/Count's max: past 255 it catches
  8-bit index math). Our own effects index the strip with `random16(lim)`, never
  `random8(_num_leds)` (its `uint8_t` lim wrapped: 300 LEDs sparkled only on the first 44). `tools/gen_wled_fx.py` regenerates the registry for both sides
  (`WledFxList.cpp`, the app's `catalog.ts`) from the ported files + WLED's metadata. C++
  leaves argument/operand evaluation order unspecified, so every expression with two RNG
  calls is sequenced into locals (a deliberate deviation from verbatim). Effect settings
  (`$LED/Effect`, the hooks, `$LED/BallBg`, `$LED/Palette`) are `ListSetting`s: names in
  flash, stored by NAME under `LED/<x>2` keys, so effect ids are free to move but names are
  forever once shipped. WLED's extra sliders/checkboxes run at each effect's WLED default.

### Second board target: MKS DLC32 MAX (ESP32-S3)

Built from the same v3.9.5 base — **no FluidNC 4.0 rebase**; upstream's 4.0 S3 work is
mostly the I2S shift register and native USB CDC, and this board has neither. ESP32-S3
QFN56 rev v0.2, **8MB quad flash, no PSRAM**, **CH340** USB (so the normal UART0 console
works). Config: `config_dlc32max_thetarho.yaml`.

- **No i2so** — step/dir are direct GPIO (X 16/15, Y 7/6, Z 5/4, A 20/19, shared
  disable gpio.8); `stepping: engine: Timed`. Theta's direction pin is inverted
  (`gpio.15:low`) on our unit.
- SD is SPI on miso 12 / mosi 14 / sck 13, cs 21. **`card_detect_pin` must be
  `NO_PIN`** — the wiki says gpio.10, but IDF reads card-detect active-low and this
  board's line idles high, so a seated card reports `ESP_ERR_NOT_FOUND`.
- **LED data on `gpio.2`** (the laser TTL output on J4/J5), *not* an endstop header.
- Build `pio run -e sandtable_s3` (~52% of a 3MB OTA slot vs ~87% of 1.875MB on ESP32);
  partitions `sandtable_8MB.csv`. Upload identically with `-t upload`. CI builds both
  envs — the S3 differences are compile-time, so an ESP32-only build cannot catch a
  break on the other side.
- **Releases ship both boards.** `build-dw-release.py` loops over `TARGETS`, prefixes
  the staged filenames with the MCU (the release namespace is flat and both envs emit
  `firmware.bin`), and emits one manifest listing both processors. The offsets are per
  target and must never be shared: the S3 bootloader flashes at **0x0**, not 0x1000,
  and its littlefs sits at 0x610000. The website installer asks which board you have
  before flashing and verifies the answer against the chip esptool reports.
- **The torture gate is a coin flip on this board — do not read `[CLEAN]` as healthy**
  (2026-08-06, two back-to-back runs from a `$Bye` boot: `[FAIL]` then `[CLEAN]`, 0
  reboots both times). The FAIL was one pattern that never started, and the serial log
  gives the chain: the gate's mDNS burst (60/s, ~6x the ~10/s ceiling) drains the heap →
  `mount_to_vfs failed code 0x101` (`ESP_ERR_NO_MEM`) → `did not start: Failed to mount
  device`. **The SD remount is what runs out of memory, not the pattern reader**
  (the SD is now kept mounted — see the Gotchas — so this chain should be gone).
  The trap: the **CLEAN run reached a *lower* floor than the failing one** — 7724 bytes
  free / largest **1620**, vs 10460 / 9972 on the FAIL — with the same three mDNS sheds
  (60→120→240s backoff) in both. The gate passed only because no SD remount happened to
  land in the trough. So the pass/fail is timing, and the real signal is the board's own
  `heap_min`, not the harness verdict. Shedding mDNS at ~24k is far too late to keep the
  floor above the point where an SD remount can allocate.
  Every defense fired correctly: mDNS shed at ~24k with escalating backoff
  (60→120→240s), `Low memory:` warnings naming the in-flight URI, and the STA
  supervisor recovered a `reason 7 (NOT_ASSOCED)` drop in 5s.
  **Do not read the S3's roomy idle heap as headroom** — 139k largest at idle still
  collapses to ~10k under this load. The ESP32 **fails identically** (2026-08-20,
  DWMP2 on v0.2.0: back-to-back FAIL then CLEAN, 0 reboots both; the FAIL was one
  no-start via `mount_to_vfs 0x101` after the burst trough hit 7668 largest, file
  verified readable) — so none of this is S3-specific, and a single FAIL with 0
  reboots and a healthy heap trend means re-run the gate, not hold the release.
  The same run exercised the mDNS shed guard on shipped-path ESP32 code for the
  first time (7630 answered burst queries, no panic).
- **Multi-segment HTTP responses can stall while the board reports itself healthy.**
  Seen twice: a 58k `GET /sand_patterns` returns HTTP 200 then **zero bytes** (or a
  truncated 4k/15k), and eventually even `/sand_status` returns 0 bytes — while the
  board reports 131k largest free, `sd_ok:true`, and a ranged `/sd/` read still
  completes in 2.5s. So it is neither memory nor the SD. It does not self-heal; a
  reboot fixes it instantly and the manifest then returns all 58175 bytes in ~1s.
  **Cause not established.** Both episodes were bracketed by
  `WiFi Disconnected, reason 8 (ASSOC_LEAVE)` in the serial log, which alone would
  break in-flight TCP and is the simpler explanation — so do not assume server-side
  connection exhaustion without evidence. Note the STA retry window is
  machine-state-gated (Idle, or a job finishing), so a link drop with a pattern running
  may have no window to recover in; one episode left the board unreachable even to ping
  for >1 min with **no crash and no coredump**. Also: soak runs abort at startup
  (`could not fetch pattern manifest`) when the board is in this state — `$Bye` and
  re-check the manifest before blaming the run.

## Build / test / flash

- pio at `/opt/homebrew/bin/pio`.
- **Native tests** (fast, every change): `pio test -e tests` (~10s, googletest +
  ASan/UBSan).
- **Firmware build**: `pio run -e sandtable` (flash ~87% full).
- **The espressif32 platform is pinned** (`#v6.12.0` in `platformio.ini`, GCC 8.4).
  Upstream HEAD moved to GCC 14, where `int32_t` is `long` and FluidNC's
  `int`/`int32_t` overloads stop compiling; an unpinned URL only bites on a fresh
  install (a CI runner after its cache expires), never on a warm dev machine.
- **Flash over USB**: `pio run -e sandtable -t upload --upload-port /dev/cu.usbserial-8320`
  (~2 min; board then needs ~25-30 s to rejoin WiFi). The port is often grabbed by a
  Chrome **Web Serial** tab — if "port busy", ask the user to close it.
  The reverse trap gives **no** error: a second opener succeeds and the two
  split the byte stream (holes in both logs; the installer's XModem config read
  fails with retransmits). Known silent co-openers: a leftover
  `serial_logger*.py` soak capture, and the **AgentDeck bridge** daemon
  (launchd `dev.agentdeck.daemon`), which opens every `cu.usbserial-*` as its
  display and streams JSON lines the table runs as G-code (`error:9`). Check
  `lsof /dev/cu.usbserial-*` before any USB session.
- **Edit config.yaml without USB**: it lives on littlefs; upload over HTTP with
  `POST /files` (multipart: `path=/`, `<name>S`=size, `<name>`=bytes). Always pull the
  live config first (`GET /config.yaml`), back it up, make a minimal diff.
- **Testing convention**: put pure logic in std-only files so it's unit-testable in
  `[env:tests]` (e.g. `PlaylistParse`, `SandStatus`, `ThrTranslator`); keep I/O +
  machine state in the module. HIL tests: `python3 -m pytest hil -v`.
- **Release gate** (before every release, ~10 min): `python3 soak/soak.py
  --profile torture` — concurrent pollers + pattern cycling at 200% feed +
  scans + LED writes + abort storms against a live table; exit 0 = ship. Pass
  `--base` (the default IP is DWPro, a production table). It ends with the
  table stopped, feed reset and LEDs off (`effect=off`).
  Watch the `heap_largest` floor across releases (WARN <20k, alert <12k) —
  decay there is the OOM-panic early warning. The `household` profile is an
  optional long soak for structural changes only.
- **Field-load soak** (panic hunting): `python3 soak/realistic_soak.py --base
  http://<ip> --playlist <name> --worst` models Touch (2 Hz) + Home Assistant
  (5 s) + phone-app sessions over HTTP. Run `python3 soak/lan_burst.py --base
  http://<ip> --app-burst` next to it to add MiniDune-style UDP floods (1000 pps ×
  5 s every 300 s) with an app launch burst stacked inside each; `--kind
  icmp|icmp-big|tcp80|bcast|mdns|ssdp|...` picks other LAN traffic. Build the playlist
  from `/sand_patterns`: an app-made playlist can hold stale paths, and five
  unplayable entries in a row cancel the run, leaving the table idle.
- **Overnight real-motion soak** (playlist/motion changes, complements the torture
  gate): upload a small all-verified playlist (probe each entry readable with a
  ranged `GET /sd/patterns/<f>` → 206), set `$Playlist/Mode=loop`, a short
  `$Playlist/PauseTime` (e.g. 60), `$Playlist/Run=<name>`. Back the on-board
  `/sand_log` ring with a **serial capture** — `dwg_configs/serial_logger.py`
  (detached/nohup, DTR/RTS untouched so it does NOT reset the board; timestamps
  every line, reconnects). Morning triage greps the log for `Low memory:` (carries
  the in-flight URI), `playlist: skipping`, `canceled`, a boot banner mid-file
  (= reboot). Restore `PauseTime`, delete the test playlist, `pkill -f
  serial_logger.py` when done.

## Architecture / conventions

- **API rides command dispatch, not REST routes** (rebase-safe, serial-testable):
  `$Sand/*`, `$Playlist/*`, `$LED/*`, `$THR/Feed`, etc., plus a few `/sand_*` HTTP
  action routes (`/sand_home|stop|pause|resume|feed|led`). `GET /` serves the WiFi
  setup portal (every mode); the plain API map lives at `GET /help`.
- **HTTP is the only network surface.** `[sandtable_common]` in `platformio.ini`
  leaves out the WebUI WebSockets (`WSChannel` + the arduinoWebSockets lib; they raced
  motion and panicked the board), telnet, ArduinoOTA/espota (firmware updates are
  `/updatefw` only), `$GD`/`gpio_dump`, and every Trinamic driver + TMCStepper (motors
  are `stepstick`; a `tmc_2209:` motor key falls back to `null_motor`, so that axis
  silently never moves). Drive everything over stateless HTTP (`/command` + `/sand_*`),
  poll `/sand_status` ~1 Hz. Because of that, **every `/command` arg form
  (`plain=`, `commandText=`, `cmd=`) runs synchronously**: upstream routed the
  non-`[ESPxxx]` ones into the socket, where they could only answer 500 "WebSocket
  dead" *without running the command* — a silent no-op for any client that did not
  happen to use `plain=`.
- **Settings framework = the way to make things app-configurable**: any NVS-backed
  `Setting` is auto-readable via `GET /sand_settings` and writable via
  `$Key=value` over `/command`. Add a setting + its key in `settingsJson()`.
  **But `Setting` writes are idle-gated** (`Setting::check_state` → `IdleError`
  "Command requires idle state"; flash/NVS writes are blocked mid-motion). To
  change something **while a pattern runs**, add a non-gated path that applies
  in-memory and persists on the return to idle — e.g. `/sand_led` + `$Sand/Led`
  (a `UserCommand` with `cmdChecker=nullptr`) driving `Leds::setLive()`.
  **While a pattern is merely PAUSED**, the sand-table policy settings are
  writable: mark them `holdOk(new …Setting(…))` at their definition and
  `check_state` also accepts `State::Hold` — but only once the hold has
  *completed* (`!Stepper::isStepping()`): state reads Hold the moment the hold
  is requested, while the decel ramp still steps, and an NVS write under a
  live step ISR was the cache-panic repro (see the flash-vs-ISR gotcha). `$Playlist/*`, `$Sands/*`,
  `$LED/*`, `$Hostname`, `$Sand/Password`, `$Log/SD` and `$Sand/HomingMode`/`ThetaOffset`
  (read at home time only) are marked; machine configuration and `$THR/Feed`
  deliberately are not. This is
  what lets the app unlock its Settings screen on a pause instead of a stop —
  **a new sand setting added without `holdOk` will silently be Idle-only there.**
- **Motion from a web/non-protocol task must signal the main loop**, never block
  inline — `$H`/jogs run in `protocol_main_loop` via an event (`/sand_home` →
  `startHomeEvent`); running blocking motion in the web task starves segment prep
  (homing-crawl bug).
- The global **Job stack is shared across tasks** and guarded by a `recursive_mutex`
  (concurrent push vs pop corrupted the deque → panic).
- **We supervise the STA link ourselves** (`WifiConfig::pollStaLink`) — the arduino
  core never auto-retries `WIFI_REASON_ASSOC_LEAVE` (8, what many APs send as they
  reboot) or `AUTH_FAIL` (202), so a router's weekly restart used to leave the table
  dark until a power cycle. Retries use `esp_wifi_connect()`, never `WiFi.begin()`
  (we don't call `WiFi.persistent(false)`, so storage stays `WIFI_STORAGE_FLASH` and
  `begin()`'s `esp_wifi_set_config()` can write NVS per attempt) and never a scan.
  **The retry window is machine state-gated**: Idle or Alarm (nothing moves), or the
  moment a job (pattern or clear) finishes — `Idle` alone is not enough because an
  indefinitely looping playlist may never be observed there. Never during `State::Homing`.
- **The recovery AP parks the station; it does not run it in parallel.** After
  `$WiFi/ApFallbackMin` (default 10) minutes down, `raiseRecoveryAp()` brings the
  `DuneWeaver-<MAC4>` portal up at runtime in `WIFI_AP_STA`. The softAP shares ONE radio with
  the station and must follow its channel, so a station left hunting a missing SSID
  (the arduino core's own auto-reconnect loop does exactly that) drags the AP off
  channel and **it never beacons — the AP reports itself up at 192.168.0.1 while no
  client can see the SSID**. So raising it does `setAutoReconnect(false)` +
  `esp_wifi_disconnect()` to park the station, then probes the home network for a
  bounded 25 s every 5 min, re-parking after each miss. `dropRecoveryAp()` restores
  `setAutoReconnect(true)`. Verify AP visibility from a SECOND radio (the other table's
  `/wifi_scan`) — macOS `networksetup`/`system_profiler` scanning is unreliable enough
  to produce false negatives. **A boot-time miss with an SSID saved takes this same
  path** (plain `StartAP()` is only for a table with no SSID): a plain AP never
  re-probes, so a table powered up before its router stayed off the LAN until a power
  cycle. That path must **not** `esp_wifi_restore()` — the probes' `esp_wifi_connect()`
  reuses the station config `StartSTA()` loaded. Picking standalone from the hotspot
  (`$WiFi/Mode=AP`, applied live) stops the probes. **HIL trap:** `WiFi.begin()` arms a
  one-shot core retry for *any* disconnect reason (`first_connect`), so a test that fakes
  a boot failure right after `begin()` gets rejoined by the core, not our probe — join
  first, then `esp_wifi_disconnect()` (reason 8, never retried) to model a real miss.
- **The portal's `/wifi_save` and `/wifi_standalone` stop a running job when not Idle**
  (`Playlist::stopActive()` + `stopJobEvent`, a no-op during homing) and answer busy; the
  page retries every 2 s. Without that, an auto-play playlist (loop, 0 s pause by
  default) kept the idle-gated NVS write blocked forever and the portal sat on
  "Saving…" — customers read it as "hotspot setup only worked the first time".
- **Captive-probe routes are registered in every mode** (`WebServer.cpp`), not just when
  the board *boots* into AP: routes cannot be added retroactively, and gating them on
  boot mode would force a web-server restart to give a runtime AP a working portal.
  `CaptiveDns::start()` is idempotent and driven from `Web_Server::poll()` off the live
  radio mode.
- **Config-gated modules**: `Playlist` and `Leds` only exist if their config section
  is present.
- **Rectangular (CoreXY/Cartesian) tables play plain G-code patterns** — no polar
  translation exists for them. `.thr` translation is a per-kinematics virtual
  (`translate_line`, only ThetaRho overrides it), so with `kinematics: CoreXY:` the
  whole sand layer (run/playlists/clears/progress/skip) plays `.gcode`/`.gc`/`.nc`
  files untouched (extension list: `PlaylistParse::kPatternExts`). The API forks on
  `Kinematics::ThetaRho::active()`: `/sand_status` reports `kinematics` plus `x`/`y`
  in mm (no base `feed` — G-code carries its own F words; speed is
  `/sand_feed?pct=`, and `?mm=` answers 400), `$Sand/Goto` takes `x=`/`y=`
  (travel-clamped; theta/rho and x/y forms reject on the wrong kinematics), and the
  `playlist:` clear slots point at G-code wipe files (`adaptive` can't read a
  first-rho from G-code → random in/out). Template config:
  `config_dlc32_corexy.yaml` (soft limits on, both axes switch-homed; `$Sand/Home`
  is just `$H` there — HomingMode/ThetaOffset are polar concepts).
- **A `$LED/RunEffect`/`$LED/IdleEffect` state hook must never outrank an explicit
  effect change.** The hooks override `$LED/Effect` while the machine is Run/Jog/Home
  resp. Idle/Hold, and `off` is a legal hook value — so `$LED/IdleEffect=off` used to
  make every "turn the LEDs on" at an idle table a silent no-op: `$Sand/Led=effect=…`
  takes the *idle* branch (persist to NVS), the hook keeps rendering `off`, and
  `/sand_status` still answered `"effect":"rainbow"`, so the app claimed the LEDs were
  on. Customers report this as **"only Brightness 0 will work"** and "it works during
  the boot homing but not after" — during homing the *run* hook (usually `none`) is in
  force and a live override beats the hook anyway. `LedHook` (std-only, unit-tested)
  now suspends the hook for the current state category on any explicit effect change
  and re-arms it when the category changes; `/sand_status` reports `led.active` (what
  is really rendering) plus `led.override` (`idle`/`run`/`quiet`). The app judges its
  power button on `active`, not `effect`. When touching this, remember the hooks must
  be read fresh every frame or `=none` stops taking effect immediately.
  `$LED/IdleTimeout` (`LedIdleOff` in `LedHook.h`) is the same trap one level up: its
  off is in memory (`led.override` `timeout`), and **every `setLive` call wakes it** —
  the app's power button resends the *stored* effect, so a change detector alone would
  leave the strip dark. It counts while the machine is Idle/Alarm, so it **does** fire in a
  playlist's between-patterns pause (the Pi starts its timer at every pause) and not in Hold.
- **The session log survives warm resets.** `RingLog`'s 8 KB ring sits in `.noinit`
  DRAM (`__NOINIT_ATTR`, magic-checked, cleared on power-on), so after a panic,
  watchdog or brownout `/sand_log` still shows the lines before it, each sent as
  `prev [+N] …` (`RingLogBuf::read(markPrev)`). **Keep that prefix:** the app
  (`tableLogSync.ts mergeLogTail`) and the Pi host (`merge_board_log`) merge by
  `[+uptime]`, and raw earlier-session lines make the app mis-date the new boot and the
  Pi miss the reboot and drop its lines (replayed against both). Lines carry
  `[+uptime] @epoch` once the clock is set; the epoch must stay AFTER `[+N]` (the app
  computes boot time + N, so an epoch in that slot would date lines decades out). The boot copies
  them to `<localfs>/crash-0.log` (3 kept) right after the localfs mount, before any
  motion. `$Log/SD=ON` (default OFF) appends the ring to `/sd/logs/dw.log` at Idle only.
  For a field crash ask for `/crash-0.log` + `/sand_log` + `/sand_coredump`.
- **Progress %** = executed motion, not file-read position (the reader leads motion by
  the queued planner blocks); reported `-1` during a pre-execution clear.
- **A playlist tolerates unplayable entries; a single `$Sand/Run` does not.** In a
  playlist run a pattern that won't start (missing/renamed file, SD read hiccup) or an
  unreadable slot is logged (`playlist: skipping …`) and the run advances immediately.
  **The clear + its pattern are one unit**: a clear that won't start skips the *whole*
  item (advance to the next item's clear→pattern; `clear did not start, skipping item`),
  NOT draws the pattern un-cleared. `MAX_CONSEC_FAIL` (5) failures in a row with no
  pattern ever starting (clear-failures counted) = a dead SD, so the run cancels rather
  than spinning the carousel forever (the counter resets whenever a pattern actually
  starts). A deliberate one-shot `$Sand/Run` instead fails loudly (`canceled: file did
  not start`). Shared advance/wrap/reshuffle logic lives in `Playlist::advanceIndex`.
- **`$Playlist/Skip` is item-level and pause-free.** It skips the whole current item to
  the next one with **no** between-patterns pause (`_skip_active` flag, set when the skip
  aborts the running job, consumed at the deferred completion). Skipping during a clear
  skips its pattern too; a *natural* clear completion still runs the item's pattern and a
  natural pattern completion still pauses. While a clear draws, status `next` = this
  item's own pattern (the one the clear is preparing for), not the following item.

## Gotchas (these bit us; don't repeat)

- **Firmware that indexes a table with a stored NVS id never range-checks it**, so
  growing an id range breaks a *downgrade*, not the upgrade: v0.2.6 and older read
  `$LED/Palette` straight into a 7-entry array, and a WLED palette id (8+) there would
  read past it and crash the downgraded table. That is why the palette moved to NVS key
  `LED/Palette2` (`PaletteSetting` in `Leds.cpp`; the old value moves over once, then
  the old key is erased). Do the same for any other enum whose id becomes an index.
- **A `UserCommand` (or `Setting`) defined in a NEW .cpp can silently not exist.**
  ESP-IDF runs `.init_array` in REVERSE, and the lists are `init_priority(101/102)`
  vectors: if the new file's initializer lands after theirs in the array, it runs
  first, registers, and the list's own constructor then wipes it (`$CMD` doesn't
  show it, `$X/Y=` answers "Invalid $ statement"). Define commands in an existing
  translation unit (or check `$CMD` after adding one). Found 2026-11-15.
- **Uploads: the time is the SD directory, not the bytes.** On a card whose
  `/patterns` holds hundreds of files, every lookup there is a scan at the 8 MHz
  SD clock: `fopen("w")` ~0.7 s, a stat ~0.3 s, a new file's FAT short name
  ~0.2 s more per earlier name with the same first 6 characters, an SD mount ~80 ms.
  So an upload does ONE lookup (no stat when opening to write — `FileStream` —
  and none after the close: the bytes written are the size check) and holds the
  card mounted from its first file to its reply (`s_uploadHold` in WebServer.cpp):
  FluidPath unmounts when the last reference goes, and each remount needs a large
  free block. (Keeping the card mounted for good was tried, 2026-11-15: the mount
  holds ~28 KB, and a 20 MB request then ran out of memory. No.)
- **One upload request can carry a whole sync** (the app's background batch): the
  parser reuses one `HTTPUpload` buffer per request (the stock reset(new) per part
  allocated 8.3 KB while holding the last and aborted the board on bad_alloc),
  `uploadWrite` feeds the 120 s task watchdog, the bytes a block read takes past
  a part's boundary stay IN the upload buffer for the next part's headers (copying
  them to a heap `std::string` — up to ~8 KB of the next file — threw bad_alloc at
  the heap's low point, uncaught in the library: an abort on a warmed-up board,
  found with an RTC_NOINIT stage record + `heap_caps_register_failed_alloc_callback`,
  a 10459-byte malloc failing), an exception in the upload callback aborts the
  upload, not the board (`fileUpload`'s try/catch), and **every non-file field is kept
  for the whole request** — a request refuses its 33rd (`WEBSERVER_MAX_POST_ARGS`),
  and per-file `<name>S` size fields in a 20-file request made the heap sag until
  throughput fell 4x (6 → 34 s a file). Batches send no size fields.
  The multipart parser (vendored `libraries/WebServer/src/Parsing.cpp`) reads a
  file part in blocks (`MultipartScan::copyPart`, unit-tested); the stock one did
  a `client.read()` per byte. Bytes it reads past a part's boundary wait in
  `_formRest` for the header reads; its full-buffer flushes are 8192 bytes
  (`HTTP_UPLOAD_BUFLEN` 8320, aligned to the FileStream's 4 KB stdio buffer:
  8176-byte flushes became two SD writes and cost ~1 s per MB). Measured on DWG
  2026-11-15: small overwrite 1.5 s → ~0.55 s; 1 MB ~9 s → ~7.5–8 s (lwIP's
  5760-byte TCP window, compile-time in the prebuilt framework, and the Wi-Fi);
  a NEW file 1–3 s, the FAT short-name scans for names sharing 6 characters
  (FatFs, inside the framework). A 20 MHz `sdcard: frequency_hz` cut the
  lookups by ~35% on DWG's card but isn't in the shipped configs (untested on
  other boards and cards).
- **An aborted upload used to fail the next one**: `uploadStop` left
  `_upload_status` FAILED, the aborted request never reached its reply (where it
  is reset), so the next upload skipped creating its file and answered 500
  "upload cancelled". It resets now, and the partial file is deleted
  (`dropFailedUpload`) instead of staying truncated under its real name, where
  playlists would draw half a pattern. Write-to-temp-and-rename (keeps the old
  version) was tried: FAT's delete + rename in a big `/patterns` made every
  overwrite ~1.4 s slower, so no.
- **No upload while a job runs** (v0.2.8, `setUploadGate` in the vendored WebServer, policy
  `Web_Server::updateBlocked()`): a multipart `/upload` or `/files` gets 409 before its body is
  read. The body is read whole inside one `handleClient` in `polling_loop`, the same task that
  hands the running job its next line (`Job::channel()->pollLine`), so on v0.2.7 an app sync
  mid-pattern stopped the ball for minutes, froze the LEDs and left the app reading "offline";
  the `Web server stalled with pending connections` warning that followed is the after-effect.
  Failing the upload in its callback is NOT enough: the parser still drains the whole body.
  Uploading during play needs the job feed off the poller task first.
- **Uploads keep `/patterns/index.json` in step** (`PatternManifest.h`, tested):
  a complete pattern upload appends its key in place (the final `]` becomes
  `,"<key>"]`) after a streamed search for it, never a parse/rewrite of the
  ~20 KB file (heap). ~0.1 s per upload. Only when the manifest exists.

- **An internal-flash write (NVS, littlefs) concurrent with stepping used to
  panic the board** — `Guru Meditation … Cache disabled but cached memory
  region accessed`, PC `0xbad00bad`, backtrace CORRUPTED (don't chase it; the
  registers are the deterministic IPC-stall frame). The step ISRs are
  `ESP_INTR_FLAG_IRAM` (both the S3 Timed timer and the ESP32 I2S FIFO), so
  they keep firing while a flash op has the cache disabled — and
  `Stepper::pulse_func` reached flash twice: the virtual
  `spindle->setSpeedfromISR()` (a vtable read lands in DROM even though the
  Null override is IRAM) and `state_is()`. Fixed 2026-08-19 (skip the
  dispatch when `spindle->isNull()`, cached at `wake_up()`; `state_is` in
  IRAM) — reproduced and verified on DWMAX with alternating-value holdOk
  writes fired into the pause decel ramp (same-value writes skip NVS, which
  is why naive repros fail). **Anything new reachable from `pulse_func` must
  stay IRAM/DRAM-only: no virtual calls, no logging, no flash-resident
  tables.** The same rule covers the LED refill ISR (`NeoEsp32RmtMethodIsr`
  in `libraries/NeoESP32RmtHI`): it runs at level 4/5 through flash ops, and
  a refill held off replays stale bits mid-frame (LED flicker). The writers are everywhere (`flushLive`, `TimePersist`,
  `$THR/Feed` persist, WiFi creds, any `$Setting=` over HTTP) and all gate on
  an instantaneous idle check that races the protocol task's next job start —
  the ISR-side cleanliness is what makes them safe.

- **On the DLC32 MAX, endstop/probe/door header pins are shared nets and are useless
  for high-speed data.** The pinout table shows `IO41` = Z− **and** Door, `IO40` = Y−
  **and** Flame, `IO39` = X−, Probe **and** A−. They look like free GPIOs and they pass
  every firmware check — `Pin` accepts them as outputs, RMT configures, the LED driver
  logs success — but a WS2815 strip on `gpio.41` stays **completely dark** while the
  identical strip on `gpio.2` works. Switch-input conditioning (pull-up + debounce cap,
  doubled because two connectors share the net) swallows the 800 kHz waveform. Use a
  real output pin: `gpio.2` is the laser TTL line on J4/J5. Do not debug this in
  firmware — the firmware is fine, and the logs will keep telling you so.
- **Anything on the ESP32 that indexes GPIOs or RMT channels needs a target check.**
  Two ESP32 assumptions were wrong (not merely incomplete) on the S3: `RMT_CHANNEL_7`
  is **RX-only** there (only 0-3 transmit — now derived from
  `SOC_RMT_TX_CANDIDATES_PER_GROUP`), and `GPIOPinDetail`'s capability table marks 6-8
  and 11 flash-Reserved and 34-39 input-only, which on the S3 rejects a step pin (7),
  the shared disable (8) and an LED output (38), while `nGPIOPins = 40` makes gpio.40+
  unrepresentable. Both failure modes are silent or look like hardware faults.
- **`handleFileOps` (`/upload?action=…`) no longer lists the directory after an action**
  (v0.2.1): upstream re-listed `path` into one in-RAM JSON string, and on the
  ~2000-entry `/patterns` tree that was a `std::bad_alloc` panic + Test-Drive boot on
  **every app pattern delete** (the app worked around it with `dontlist=yes`). Now an
  action answers without `files` unless `list=yes`, every listing stops at 100 entries
  (`"truncated":"true"`), and encoder `bad_alloc` degrades to a 500. Verified on DWMAX.
- **Never `$SD/List=/patterns`, and no `$SD/ListJSON` on it either** — any on-device
  scan of that ~2000-entry tree can hang the web server / wedge an SD read mid-scan
  → poller task-WDT reboot, after which the card fails init (`ESP_ERR_INVALID_CRC`)
  until a **physical power cycle**. By design the host-pushed `/patterns/index.json`
  manifest IS the catalog — use `/sand_patterns` (serves it verbatim; ignores `?path`).
- **Never send raw realtime/control bytes in the `/command` query** (`%9F`, `%18`,
  etc.) — a high byte breaks URL parsing and wedges the web server. Use the dedicated
  routes.
- **Always `$H` before motion tests** — unhomed position/rho readings are garbage.
- **FluidNC YAML**: comments only as full lines at **column 0**; keep lines short
  (long early-line values broke XModem parsing).
- **Runtime `$/path=value` config changes do NOT persist** — config.yaml is reloaded
  fresh each boot; edit the file to persist.
- **A config.yaml key silently shadows an NVS `Setting` of the same name.**
  `settings_execute_line` searches the config tree **before** `Setting::List`, so a
  top-level `foo:` item makes `$Foo=bar` a *runtime config write* — it answers Ok,
  reads back the new value, and evaporates on the next boot, while the real NVS
  setting becomes unreachable by name. This is what made tables un-renameable
  (`hostname:` vs `$Hostname`, shipped v0.1.0–v0.1.17). When a config key and a
  setting must coexist, hide the config item from the runtime handler
  (`if (handler.handlerType() != Configuration::HandlerType::Runtime)`) and let it
  seed the setting's **default** instead — see `MachineConfig::group`. Before adding
  any top-level config item, grep the settings list for a name collision.
- **`POST /upload` (and `/files`) takes the destination path from the multipart
  FILENAME, not a `path` field/arg** — `filename=/playlists/x.txt` lands it there; a
  bare `filename=x.txt` with `path=/playlists` lands it at the **SD root** (the size
  field must match: `/playlists/x.txtS`). Delete is the query form
  `/upload?path=/playlists&action=delete&filename=x.txt`. (COMMANDS.md/API.md examples
  were wrong about `path=` until 2026-07-18.)
- **Never hold all playlist pattern paths in RAM.** A big playlist (188+ entries) as
  a contiguous buffer / vector-of-strings needs a multi-KB allocation the fragmented
  ESP32 heap often can't satisfy → `std::bad_alloc` → `terminate()` → `abort()`/reboot
  (hit us building the whole path list at boot auto-play). `Playlist` keeps ONLY the
  shuffled `_order` array of line indices; the path for the current item is read back
  off the SD `.txt` on demand (`Playlist::resolveCurrent` via `scanValidLines`), once
  per pattern advance. Anything that touches the SD in the poller must also degrade
  gracefully (catch `std::exception`), never let an allocation failure escape.
- **mDNS answers ~10 queries/sec, full stop — above that it kills the board.** IDF's
  `_mdns_scheduler_run()` dispatches exactly ONE queued response per 100 ms timer tick
  (no loop), while the `_mdns_server->tx_queue_head` they queue on is an **unbounded**
  linked list, and each answered query holds ~128 bytes until it is transmitted.
  Measured on DWMP: 10/s flat, 15/s loses 30 KB in 20 s, 20/s loses 61 KB, 30/s panics.
  It is a pure backlog, not a leak — silence returns every byte (4 bytes unrecovered of
  74088 after 4 min). **Raising the mDNS task priority does nothing** (measured: zero
  change) — the scheduler runs on the *esp_timer* task, and one-per-tick is structural,
  not starvation. Only queries we actually answer cost anything (`_http._tcp`,
  `_services._dns-sd._udp`, `<host>.local`); queries for other names are
  free. `Mdns::poll()` therefore sheds the responder under a 24 KB free-heap floor and
  restores it after a backoff — it must shed *above* the web server's floors (15 KB warn
  / 10 KB 503 / 6 KB RST) so discovery gives way before the app's lifeline does.
  Anything added to `Mdns::add`/`addTxt` is replayed on restore, so it must stay
  recorded in `_services`/`_txt`.
- **A heap at zero reboots via a bizarre route — don't chase the backtrace's top frame.**
  IDF logs an OOM through `ESP_LOGE`, which is the board's *first* stdio write (the IDF
  log level is ERROR and nothing else ever logs), so `uart_write` lazily creates its VFS
  mutex, `xQueueCreateMutex` fails too, and `lock_init_generic` answers with `abort()`.
  A backtrace ending `_udp_recv → esp_log_write → uart_write → lock_init_generic → abort`
  means **"the heap was already empty"**, not "mDNS is broken" — whatever allocated first
  is just the messenger. The next boot then shows `Skipping configuration file due to
  panic` → Test Drive → `SDCard not configured`.
  **Zero heap must be survivable, and HIL proves it** (2026-11-28, DWMP). Forced
  exhaustion found three abort routes behind that one, all fixed:
  - **The `Low memory:` warning itself:** `LogStream` builds a `std::string`. The
    warning now waits until a 4 KB block is free and reports the dip after the fact,
    with the in-flight request captured at the trough (`Protocol.cpp`).
  - **Any C++ throw:** the IDF build's exception emergency pool is 0 bytes, so
    `bad_alloc` could not allocate itself (`__cxa_allocate_exception` → terminate).
    `-Wl,--defsym` points `__cxx_eh_arena_size_get` at `FluidNC/esp32/eh_pool.c`, a
    1 KB pool. A task's first throw also mallocs its `__cxa_eh_globals`, so **every
    task that runs firmware C++ calls `dw_prime_eh_globals()` at start** (loopTask in
    `setup()`, poller, output_loop). Add it to any new task.
  - **The lazy stdio lock above:** `setup()` writes one newline to stdout at boot.
  - **The catch sites:** a pool only helps where something catches. `loop()` catches
    `std::bad_alloc` and re-runs the protocol loop once, like `AssertionFailed`.
    `output_loop` drops the one log line. The WiFi event callback, which runs on
    the `arduino_events` task, primes and catches everything. The poller already
    catches.
  On DWMP the hooks build survived 0, 500 and 2000 ms at ~150 bytes free, both at
  Idle and mid-pattern under the `--worst` clients. Motion carried on. Not covered:
  the web server's own allocations at zero, because the probe runs inside a handler.

  **What still dies at zero heap, and the nets under it.**
  - lwIP is prebuilt and asserts when a timer re-arm cannot allocate (`sys_timeout_abs …
    MEMP_SYS_TIMEOUT is empty`, coredump task `tiT`). Any heap held at zero for about a
    second kills it, and nothing in our code can catch that.
  - **One panic no longer means Test Drive.** `FluidNC/esp32/restart.cpp` counts panic boots
    in RTC memory, and only the *second in a row* skips config.yaml. A healthy 10 minutes
    clears the count. A single panic reboots, homes and plays on, logging
    `Restarted after a panic; loading the configuration`. Verified on DWMP.
  - **Silent WiFi death.** The driver logs `wifi:fail to alloc timer` at zero heap. Once the
    link died silently, with no disconnect event and `WiFi.status()` still connected, and the
    table stayed off the LAN until a power cycle. `NetFilter::poll()` counts every station frame
    in the RX hook. After 60 s with none it ARPs the gateway. If that brings nothing it
    reconnects, and if the link is still dead 60 s later it restarts.

  - **The heap reserve** (`FluidNC/esp32/heap_reserve.c`). A 4 KB block is held back. IDF's
    failed-alloc hook frees it and opens a 2 s emergency window: the RX hook admits only
    recovery frames, mDNS sheds, and new HTTP connections are reset. `-Wl,--wrap=malloc/calloc`
    retries a failed allocation once, so lwIP's `mem_malloc` (verified: it calls
    `__wrap_malloc`) gets the freed block. The protocol loop re-arms the reserve above 32 KB
    free and logs `Heap reserve was spent`. An adversarial hold (`$Test/Exhaust=1000,bg`
    re-grabs every freed byte) still kills lwIP. That is by design, and the realistic bar is
    the soak.

  Coredumps are real since this change. The upstream stub `FluidNC/esp32/coredump.c`
  that no-op'd them was deleted, so `/sand_coredump` returns the crashing task and
  backtrace. Decode it with `xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf`, using
  **that build's ELF** (keep it). Probe the plumbing with a test build,
  `PLATFORMIO_BUILD_FLAGS="-DDW_TEST_HOOKS" pio run -e sandtable`. It adds
  `$Test/Panic` (abort → expect `present:true`) and `$Test/Exhaust[=hold_ms]` (malloc
  to zero, `ESP_LOGE`, throw and catch a `bad_alloc`, free; logs `Test/Exhaust
  survived … bad_alloc caught`). Never ship a hooks build.
  **The real coredump costs ~5.6 KB of static DRAM** (measured v0.2.9 → v0.2.11: ~2 KB
  of IDF coredump buffers, ~3.5 KB of its log strings, which the prebuilt lib keeps in
  DRAM because they print with the cache off). With the 4 KB reserve, 1 KB eh pool and
  the ~1.5 KB chunk buffer, that is why idle heap fell ~12.5 KB at v0.2.10: all
  deliberate, none of it a leak.
- **The station RX hook is ours** (`WebUI/NetFilter.cpp`). It replaces the IDF glue's
  `esp_wifi_internal_reg_rxcb` callback on every connect (the glue re-registers its own on
  connect) and forwards to `esp_netif_receive` exactly as the glue does.
  - **`$Net/Filter=ON`** (runtime-only, OFF at boot) rate-limits the classes that measurably
    cost heap, using the std-only, unit-tested policy in `NetFilterPolicy.h`: ICMP echo
    10/s, new SYNs to :80/:23 30/s, non-DHCP/DNS/NTP/mDNS UDP 50/s, IPv4 fragments 20/s.
    `$Net/Filter` with no value prints passed/dropped counts.
  - **Measured on DWMP:** 1400 B pings at 500/s cost −10 KB with the filter off and ≈0 with it
    on. HTTP, ping and mDNS are unaffected.
  - **A static `UserCommand` in a WebUI file is lost**, because it is constructed before
    `Command::List`. Register WebUI commands at runtime (`new …`), as `make_wifi_settings` does.
- **WiFi dynamic RX buffers are capped at 8 — don't raise them.** Each queued frame costs
  ~2 KB of heap, and the WiFi lib's default of 32 let any LAN device bursting
  1000–2000 packets/s at the table pin ~65 KB: a field Mini Pro logged `http idle,
  pend=0` craters to 948 bytes every 5 minutes with mDNS off (reproduced on DWG with
  unicast UDP). `WiFi.setBuffers(4, 8, …)` in `WiFiConfig::init()` (must run before the
  first `WiFi.mode()`) cuts that to ~24 KB with no measurable upload slowdown, and
  concurrent uploads + polling stay error-free. A low-memory dip with `http idle` and no
  mDNS in play means inbound packets, not a firmware leak.
- **The SD stays mounted after its first mount — don't go back to unmount-per-job.**
  A mount (`sd_mount(5)`) allocates ~27 KB in ONE block (5 FILs × 4 KB sector buffers
  + the FATFS window), and upstream's `FluidPath` unmounted whenever the last path
  dropped, so every job start remounted on whatever the heap had become. Once the
  largest free block fell under ~27 KB (a packet burst or the torture gate does it),
  every start failed `mount_to_vfs failed code 0x101` → `Failed to mount device`
  until a reboot, at Idle with 70 KB free and `sd_ok:true`. The first mount (the
  boot SD check) is now pinned; `FileStream::setup()` drops the pin on an
  `EIO`/`ENODEV` open failure, so a glitched or swapped card is re-probed on the next
  use. Read `heap_largest` against that block size, not just the 12k alert floor.
- **The ESP32 build does not link the framework's WiFi libraries**: it takes the
  newer set in `FluidNC/ld/esp32/sandtable/` (its README says why and which). The S3
  build still uses the framework's.
- **`CrashRecord.cpp` runs inside the panic handler** (link-time `--wrap` of
  `panic_abort` / `esp_panic_handler`, flags in `platformio.ini`), and its
  `heap_caps_free` wrap runs before every free on the board. Everything it calls
  there must be IRAM, allocate nothing, log nothing, and read only memory that
  `readable()` approves; a fault inside it loses that crash's record and IDF's own
  output. Its `crash:` lines (in `/sand_log`, `crash-N.log`) decode only against the
  crashing build's ELF: releases since v0.3.4-rc1 publish `<mcu>-firmware.elf`
  (RELEASING.md). Verify a change with the `DW_TEST_HOOKS` `$Test/*` crash commands.
- **The `heap_caps_free` wrap skips a free of a block that is already free**
  (since v0.3.4-rc4): the ESP32 WiFi driver frees one TX buffer twice, 1 ms apart, from
  `ppTask → ppProcTxDone → esf_buf_recycle`, which panicked one field table every ~2
  days, on both WiFi library versions. The skip is logged (`heap: skipped a double
  free`) and counted in `/sand_status` `double_frees`. A block handed out again
  between the two frees looks in use, so that double free still corrupts silently; a
  broken canary on a block in use (an overrun) still panics.
- **AMPDU TX is off (`__wrap_esp_wifi_init` in `WifiConfig.cpp`) -- don't turn it on
  with a 4.4 WiFi library.** It is the likely source of that double free: `ppProcessTxQ`
  keeps a stale pointer to a frame it already sent when it falls back from AMPDU to
  normal frames. rc4 then crashed there instead (LoadStoreError in
  `pp_coex_tx_request`, 2026-12-29). Espressif fixed it for IDF 5.1+ only
  (esp32-wifi-lib `053b6d2b`).

## Key files

`FluidNC/src/`: `SandApi.{h,cpp}` (`$Sand/*`, `/sand_*` JSON), `SandStatus.{h,cpp}`
(status JSON + progress math), `Playlist.{h,cpp}` + `PlaylistParse.{h,cpp}` (playlist
state machine + clear policy, single-run `$Sand/Run … clear=`), `Leds.{h,cpp}` + `LedHook.h` (state-hook precedence, std-only),
`RingLog.{h,cpp}` + `RingLogBuf.h` (`/sand_log` ring in no-init RAM, crash-N.log,
`$Log/SD`; the ring math is std-only), `Kinematics/ThetaRho.cpp`, `InputFile.cpp`
(progress), `Protocol.cpp` (homing event,
job stack), `WebUI/WebServer.cpp` (routes), `WebUI/WifiConfig.{h,cpp}` +
`WebUI/WifiPortalPage.h` (WiFi setup portal: fallback AP = captive setup page,
`$WiFi/Mode=AP` = standalone hotspot answering OS probes as "online"; `/wifi_*`
routes), `WebUI/CaptiveDns.{h,cpp}` + `DnsQuery.{h,cpp}` (captive DNS). Configs:
`dwg_configs/` (untracked, per-table + backups).

- **Captive DNS is a native lwIP responder** (`WebUI/CaptiveDns`, per-query policy
  in std-only `DnsQuery`), NOT the arduino `DNSServer`. The old `DNSServer` could
  only wildcard *every* name to the softAP IP, which funnelled the connected
  phone's entire background traffic at the single-client web server in AP mode
  (each hostname → a TCP connection it can't drain → heap/PCB exhaustion → wedge).
  The responder instead answers per-query: **fallback AP** resolves everything to
  the table (setup sheet pops); **standalone AP** resolves ONLY the OS
  connectivity-probe hosts (`DnsQuery::kProbeHosts` — keeps the phone attached and
  "online") and returns NXDOMAIN for everything else, so background apps never open
  a socket to the table. Extend the probe list for new OSes; keep it to genuine
  probe hosts, not general CDNs, or the storm returns.

**`libraries/WebServer/` is a vendored fork** of the Arduino WebServer (shadows the
framework copy via `lib_extra_dirs`): shorter head-of-line waits, RST-close on
ABORTED clients only (never after a served response — linger-0 close discards
unflushed response bytes), liveness accessors for the accept-queue self-heal
watchdog in `Web_Server::poll()` — an aborted-client storm (status poller racing an
async WiFi scan) used to wedge the single-threaded server for minutes — and layered
low-heap shedding: 503 "busy: low memory" under a 12 KB floor (`/sand_status` and
stop/pause/resume exempt), RST-at-accept under an 8 KB hard floor (and for 2 s after any
failed allocation), write backpressure under 14 KB free, and `/sd/` file
streams abort themselves under 12 KB. Root cause of the deep dips: **every client
queued behind the single-threaded server pins ~2 KB of lwIP buffers**, and a
monolithic multi-MB `/sd/` transfer (preview shards) keeps the server deaf for
30+ s while they stack (measured 3.3 KB floor in the wild). `/sd/` GETs support
HTTP Range (`HttpRange.{h,cpp}`, std-only) so clients pull big files in bounded
chunks instead.
Changes are tagged `DW fork:`; see `libraries/WebServer/README.md` before bumping
the framework.

## Docs — keep current

[`COMMANDS.md`](COMMANDS.md) is the copy-paste command cheatsheet; [`API.md`](API.md)
is the stable contract + JSON schema. **Whenever a command, route, setting, or its
behavior changes, update `COMMANDS.md` (and `API.md` if the interface changes) in the
same change** — add new commands, remove deleted ones, fix altered semantics. Treat
docs as shipping with the code.
