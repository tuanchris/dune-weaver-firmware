# Sand-table command reference (copy-paste)

Practical quick-reference for driving the headless FluidNC sand table over HTTP.
For the stable contract + JSON schema see [API.md](API.md); for the firmware
behind each command see `FluidNC/src/SandApi.cpp`, `Playlist.cpp`, `Leds.cpp`,
`Kinematics/ThetaRho.cpp`, `WebUI/WebServer.cpp`.

> Maintained doc — keep this in sync when commands change.

## Setup

```bash
B=http://192.168.68.160       # LAN IP (preferred); or the mDNS name, e.g. http://DWMP.local
#   hostname = $Hostname if you have set it, else `hostname:` from config.yaml (this table: DWMP)
```

- In a shell, `\$` escapes the `$` so it isn't treated as a variable.
- Encode **spaces** in a URL as `%20` (matters for `$Sand/Run ... clear=`).
- **Reads** → use the `/sand_*` JSON routes (multi-client, work during motion).
- **Actions** → `/command?plain=$...` (fire-and-forget; confirm via a status poll)
  or the dedicated `/sand_*` action routes.
- All `$.../...` **settings are NVS-persisted** (survive reboot).

---

## Read state (JSON, safe during motion, any number of clients)

```bash
curl "$B/sand_status"        # state, kinematics, theta, rho, feed, feed_override, running, file, progress, elapsed,
                             #   kinematics = "ThetaRho" (round: theta rad / rho 0..1) or "CoreXY"/"Cartesian"
                             #   (rectangular: position reported as x/y in mm instead of theta/rho, feed=0
                             #   because each G-code pattern carries its own F words)
                             #   playlist{active,index,total,name,next,last,clearing,quiet,pause_remaining,pause_total}, led{}
                             #   pause_remaining/pause_total = sec left / full length of between-patterns pause
                             #   (both -1 if not pausing); bar fill = (pause_total-pause_remaining)/pause_total
                             #   elapsed = sec the pattern has run, pauses left out (v0.2.9+; -1 if idle); ETA: remaining = elapsed*(1-progress)/progress,
                             #   finish = client_now + remaining. Monotonic (not a timestamp); gate on state=="Run" & progress>~0.03.
                             #   next = shuffle-aware "up next" (while clearing=true it's THIS item's own pattern,
                             #     the one the clear is preparing for; otherwise the following item);
                             #     last = just-finished pattern = what's on the table now
curl "$B/sand_patterns"      # serves /patterns/index.json manifest if present (full recursive catalog,
                             #   paths relative to /patterns); else top-level /patterns/* (non-recursive,
                             #   .thr .gcode .gc .nc). Run any pattern by full path: $Sand/Run=/patterns/sub/x.thr
curl -sD- "$B/sand_patterns" -o/dev/null | grep -i etag   # manifest carries an ETag; revalidate to skip re-downloads:
curl -H 'If-None-Match: "<etag>"' "$B/sand_patterns"      #   unchanged catalog -> 304 Not Modified (no body)
curl "$B/sand_playlists"     # JSON array of /playlists/*.txt
curl "$B/sand_settings"      # JSON of all app settings (speed, LED, playlist, quiet hours)
curl "$B/sand_bootlog"       # plain-text boot log ($SS); after a PANIC reset it still holds the
                             #   previous boot's log (RTC RAM) -> the on-device crash breadcrumb
curl "$B/sand_log"           # rolling session log (last ~8KB, "[+uptime_s] @epoch" once the clock is set): playlist end
                             #   reasons, SD errors, alarms. Sessions before a warm reset (panic,
                             #   watchdog, $Bye, OTA) come first, as "prev [+N] ..." lines above a
                             #   "=== reboot (<reason>) ===" line; a power cycle clears them
curl "$B/crash-0.log"        # the log from before the last panic/watchdog/brownout reset, saved to
                             #   littlefs at the next boot (crash-1.log, crash-2.log = older); 404 = none.
                             #   After a panic/WDT its "crash:" lines (also in /sand_log) give the cause,
                             #   the poller's step, and backtrace PCs; decode them with the build's ELF
                             #   (each release ships it: esp32-firmware.elf / esp32s3-firmware.elf):
                             #   xtensa-esp32-elf-addr2line -pfiaC -e esp32-firmware.elf 0x400d1234 ...
                             #   An overrun adds "bad free of <addr>" and "bt earlier free by <task>".
                             #   A double free no longer reboots (v0.3.4-rc4): /sand_log gets "heap:
                             #   skipped a double free" + "heap: earlier free by <task>" (both backtraces)
                             #   and /sand_status counts them in "double_frees"
curl "$B/command?plain=\$Log/SD=ON"   # also append the log to the SD card (default OFF), at idle only,
curl "$B/sd/logs/dw.log"     #   at most once a minute; rotates at 256 KB to dw.1.log. Survives power
                             #   cuts, but a cut DURING an append can damage the card's FAT
curl "$B/sand_coredump"      # last crash: task, PC, backtrace addrs (survives reboot; ?erase=1 clears; empty through v0.2.9)
# decode: ~/.platformio/packages/toolchain-xtensa-esp32/bin/xtensa-esp32-elf-addr2line \
#           -pfiaC -e .pio/build/sandtable/firmware.elf <backtrace addrs>
```

`/sand_status` also reports health: `sd_ok` (boot-time SD readability probe; omitted
if no SD configured), `last_reset` (`power_on|software|panic|task_wdt|brownout|…` —
panic/wdt/brownout mean a crash), `uptime` (seconds; a drop between polls means
the board silently rebooted), and heap telemetry: `heap` (free now), `heap_min`
(low-water since boot), `heap_largest` (largest free block — heap flat while this
decays = fragmentation heading for an OOM panic), and `double_frees` (double frees
skipped since boot instead of rebooting; omitted when 0).

Identity: `mac` (lowercase STA MAC — the table's stable ID; also in the mDNS TXT
record as `mac=`, so apps key saved tables by it) and `hostname` (the configured
network name, e.g. `DWMP`).

`progress` is a `0..1` fraction, or `-1` when unknown. During a **pre-execution
clear** `playlist.clearing` is `true` and `progress` tracks the *clear* file's own
0→1 — show a separate "Clearing…" bar that resets when the chosen pattern starts.

---

## Run / stop patterns

```bash
# Plain run (.thr translated on the fly by ThetaRho kinematics)
curl "$B/command?plain=\$SD/Run=/patterns/star.thr"

# Rectangular (CoreXY/Cartesian) tables run plain G-code patterns the same way
# (.gcode/.gc/.nc, host-generated e.g. by Sandify; no translation, each file
# carries its own feeds). .thr files only play on ThetaRho kinematics.
curl "$B/command?plain=\$Sand/Run=/patterns/grid.gcode%20clear=sideway"

# Run with a pre-execution clear (clear sequenced first, then the pattern)
#   clear = none | adaptive | in | out | sideway | random   (adaptive picks in/out
#   from the pattern's first rho, never sideway).  Needs a playlist: config section.
#   Filenames may contain spaces (%20 in the URL); clear= must be the LAST token.
curl "$B/command?plain=\$Sand/Run=/patterns/star.thr%20clear=adaptive"
curl "$B/command?plain=\$Sand/Run=/patterns/13b%20Battlesbury%20(C%20C).thr%20clear=adaptive"

# Clean stop (decel to Idle, keeps position, no re-home needed).
# Stops the WHOLE sequence: if a pre-execution clear or a playlist is running,
# it halts everything rather than advancing clear->pattern or pattern->next.
curl "$B/sand_stop"

# Pause / resume mid-pattern
curl "$B/sand_pause"
curl "$B/sand_resume"
```

---

## Homing

```bash
curl "$B/sand_home"                       # home honoring $Sand/HomingMode, via the main loop (safe)
curl "$B/command?plain=\$Sand/Home"       # same, over /command (mode-aware)
curl "$B/command?plain=\$H"               # force a sensor ($H) home, raw
curl "$B/command?plain=\$X"               # unlock from Alarm without homing

# Homing mode (persisted setting; default sensor):
curl "$B/command?plain=\$Sand/HomingMode=crash"    # blind crash-into-stop homing
curl "$B/command?plain=\$Sand/HomingMode=sensor"   # limit-switch $H homing
curl "$B/command?plain=\$Sand/HomingMode"          # read current mode

# Theta zero offset / "Sensor Offset" (degrees; persisted; -360..360; default 0):
curl "$B/command?plain=\$Sand/ThetaOffset=90"      # pattern theta=0 sits 90 deg from home
curl "$B/command?plain=\$Sand/ThetaOffset"         # read current offset
curl "$B/command?plain=\$Sand/HomeOnBoot=OFF"    # skip homing at boot (ON, the default, homes even with no startup line)
```

- `/sand_home`, `$Sand/Home`, playlist homes (`$Playlist/AutoHome`, the auto-play
  fallback home) and the boot startup line all honor `$Sand/HomingMode`.
- **Sensor** mode (default): the limit-switch `$H` cycle (gpio.36 theta, gpio.35 rho),
  with `after_homing` re-centering to 0,0.
- **Crash** mode: drives the rho (Y) carriage blindly into its physical center stop
  (no switch, no stall detection — plain stepsticks), then declares that position
  theta=0, rho=0. Theta is **not** moved, just zeroed in place. Jog feed is a fixed
  gentle seek rate; overshoot is full rho travel + margin.
- **Theta offset** (`$Sand/ThetaOffset`, degrees): applied at home time by **both**
  modes — pattern theta=0 is placed that many degrees from the home reference (the
  limit switch in sensor mode, the crash position in crash mode). Idle-gated;
  re-applied on the next home (so change it, then re-home for it to take effect).
  Honored on boot only via `startup_line0: $Sand/Home` (not raw `$H`).
- For the **boot** auto-home to honor crash mode, set the startup line to the
  mode-aware command in config.yaml: `macros: startup_line0: $Sand/Home`
  (the older `startup_line0: $H` always does sensor homing).
- `$Sand/HomingMode` is also returned by `GET /sand_settings`.
- **Cartesian (CoreXY) tables**: `$Sand/Home` is always a plain `$H` — crash mode
  and `$Sand/ThetaOffset` are polar concepts and are ignored there.

```bash
# Goto an absolute theta (radians) and/or rho (0..1) - manual positioning between
# patterns (idle only; either or both axes, omitted axis stays put).
curl "$B/sand_goto?theta=3.14159&rho=0.5"   # both
curl "$B/sand_goto?rho=0"                    # rho only -> center
curl "$B/sand_goto?theta=6.28318"            # theta only -> one turn from 0
#   409 if a pattern is running / unhomed. Same via command: $Sand/Goto theta=.. rho=..
#   Rectangular (CoreXY/Cartesian) tables use x/y in mm instead (clamped to the
#   machine travel; forms not mixable, wrong form for the kinematics -> 400):
curl "$B/sand_goto?x=200&y=150"              # same via command: $Sand/Goto x=200 y=150
```

---

## Speed

```bash
curl "$B/sand_feed?mm=500"                # base rate in mm/min (0..100000), works mid-pattern (ThetaRho only:
                                          #   G-code patterns carry their own F words -> 400, use pct= instead)
curl "$B/command?plain=\$THR/Feed=2000"   # same base rate, but idle-only + NVS-persisted
curl "$B/sand_feed?pct=150"               # scale the base rate by an absolute % (10..200), mid-pattern
curl "$B/sand_feed?d=up"                  # override + (coarse, +10%)
curl "$B/sand_feed?d=down"                # override - (coarse, -10%)
curl "$B/sand_feed?d=reset"               # back to 100%
#   effective speed = base mm/min (feed) * feed_override% / 100; poll /sand_status for feed + feed_override.
#   ?mm during a run is in-memory and persists across the whole playlist/run, then is flushed to
#     $THR/Feed so a speed set mid-pattern sticks as the new default. The flush lands on the return
#     to idle: on natural completion right away, and on a stop once motion drains. A pause keeps the
#     speed in memory (flash writes are blocked mid-Hold) and it persists at the next idle;
#   ?mm while idle persists to $THR/Feed immediately.
```

`/sand_status` reports `feed` (programmed) and `feed_override` (live %); effective
rate = `feed * feed_override / 100`.

---

## LEDs (only if `leds:` is configured; this table: 49 px on gpio.32, RGB)

```bash
curl "$B/command?plain=\$LED/Effect=fire"        # see effect list below
curl "$B/command?plain=\$LED/Palette=ocean"      # default, or one of 67 palettes (list below)
curl "$B/command?plain=\$LED/Color=FF0000"       # primary color, RRGGBB hex
curl "$B/command?plain=\$LED/Color2=0040FF"      # secondary color (used by 'gradient')
curl "$B/command?plain=\$LED/Brightness=80"      # 0..255, master over every effect
curl "$B/command?plain=\$LED/Speed=50"           # animation speed 1..255
curl "$B/command?plain=\$LED/Intensity=128"      # 0..255, WLED's 2nd slider (see below); 128 = default look
curl "$B/command?plain=\$LED/Count=60"           # strip length 1..400, applies on the next frame (idle/paused)
curl "$B/command?plain=\$LED/Order=GRB"          # wire color order (GRB, RGB, ..., GRBW), next frame (idle/paused)
curl "$B/command?plain=\$LED/Pin=18"             # data GPIO in place of data_pin (-1 = data_pin), after a restart
curl "$B/command?plain=\$LED/White=accurate"     # RGBW strips only: none|brighter|accurate|max
```

**LED count:** `num_leds` in config.yaml is only the factory default; `$LED/Count`
(NVS) overrides it and survives reboots, so set the count with the setting, not
the file. Setting it back to the config value clears the override. A shorter count
blanks the tail it drops. `$/leds/num_leds=` is no longer accepted at runtime (it
changed the count without resizing the buffers).

**LED data pin:** same shape again — `data_pin` in config.yaml is the factory pin
and `$LED/Pin` (NVS) moves the strip to another GPIO, read at boot only, so it
applies after a restart (`$Bye`). `-1` (default) = `data_pin`. It accepts only
`data_pin`, the GPIO in use, or a native output GPIO no config item claims that
isn't a boot-strapping or console pin (ESP32: not 0, 1, 2, 3, 5, 9, 10, 12, 15,
29 — 9/10 are the flash on WROOM modules, 29 doesn't exist; S3: not 0, 3, 19,
20, 35, 36, 37, 43, 44, 45, 46 — 35-37 are octal flash/PSRAM on some modules); anything else answers `Invalid value` and logs the
choices. `/sand_settings` lists them as `"LED/Pins"` (e.g. `"4,18,19,22,23,25,26,27,32"`
on a DLC32 V2.1), with `"LED/PinActive"` (driving the strip since boot) and
`"LED/PinConfig"` (`data_pin`); `LED/Pin` differing from the active pin = a
restart pending. A stored pin that isn't free at boot (a config edited since)
is logged and `data_pin` used, so a pick can never stop the board booting. The
override is its own pin, never written into config.yaml by `$CD`.

**LED color order:** same shape — `color_order` in config.yaml is the factory
default and `$LED/Order` (NVS) overrides it: any of the 30 valid orders (a
permutation of `RGB`, or of `RGBW` with the W anywhere), case-insensitive, applied
on the next frame. Switching between a 3- and a 4-letter order reallocates the
wire buffer (3 <-> 4 bytes/pixel); with no memory for it the old order keeps
running and the next frame retries. If red shows as green, the order is wrong.
`$/leds/color_order=` is no longer accepted at runtime (it could switch 3 <-> 4
bytes/pixel without resizing the buffer).

**RGBW strips (SK6812 RGBW etc.):** set a 4-letter order — `$LED/Order=GRBW`, or
`leds: color_order: GRBW` in config.yaml; the W can sit anywhere — and the driver sends 4 bytes
per pixel. The effects stay 24-bit RGB; `$LED/White` picks how the W byte is derived
per pixel, mirroring WLED's auto-white modes: `none` (W always 0, white die unused —
WLED's "manual only"), `brighter` (W=min(R,G,B), RGB untouched), `accurate`
(default: W=min(R,G,B) and subtracted from RGB, so colours stay true and whites move
onto the white die), `max` (W=max(R,G,B)). Ignored on 3-byte strips;
`/sand_status` `led.rgbw` tells a client whether it applies.

Palettes (`$LED/Palette=<name>`), WLED's model: `default` (WLED's "Default") keeps
each effect's own colors — the color wheel for the **auto-hue** effects, Color/Color2
for the color effects, the built-in colors of `fire`, `pacifica` and `aurora`. Any
other palette recolors every effect except `static`, `pride`, `police` and `ball`: the
auto-hue ones draw from it, the color effects take it **in place of Color** (Color2
stays), e.g. `Palette=ocean` gives an ocean `colorloop`, `breathe`, `theater`, `fire`.
`rainbow` is the old name of `default` and is still accepted (older apps send it);
WLED's "Rainbow" palette is `spectrum`.

Ours: `ocean lava forest party cloud heat sunset`. WLED's (v0.15 data, its order;
WLED's "Sunset" is `sunset_real`, "Red & Blue" is `red_blue`): `spectrum`, `rainbow_bands`, `sunset_real`, `rivendell`, `breeze`, `red_blue`, `yellowout`, `analogous`, `splash`, `pastel`, `sunset_2`, `beech`, `vintage`, `departure`, `landscape`, `beach`, `sherbet`, `hult`, `hult_64`, `drywet`, `jul`, `grintage`, `rewhi`, `tertiary`, `fire`, `icefire`, `cyane`, `light_pink`, `autumn`, `magenta`, `magred`, `yelmag`, `yelblu`, `orange_teal`, `tiamat`, `april_night`, `orangery`, `c9`, `sakura`, `aurora`, `atlantica`, `c9_2`, `c9_new`, `temperature`, `aurora_2`, `retro_clown`, `candy`, `toxy_reaf`, `fairy_reaf`, `semi_blue`, `pink_candy`, `red_reaf`, `aqua_flash`, `yelblu_hot`, `lite_light`, `red_flash`, `blink_red`, `red_shift`, `red_tide`, `candy2`.

`/sand_settings` reports `"LED/Palettes"` (read-only, the palette count) on firmware
that has these; older firmware has only the first eight (`rainbow` = id 0) and
applies them to the auto-hue effects only. Tables: `FluidNC/src/LedPalettes.h`,
generated with the app's copy by `tools/gen_led_palettes.py`. The palette now lives
under NVS key `LED/Palette2` (moved once from `LED/Palette` at boot): firmware up to
v0.2.2 indexes its 7-entry table with the raw stored id, so a WLED palette left in
the old key would crash a table downgraded to it.

Effects (`$LED/Effect=<name>`). **· palette** = a picked palette replaces that color:

| Name | What it does | Uses |
|------|--------------|------|
| `off`       | all pixels dark                                         | — |
| `static`    | solid fill                                              | Color |
| `rainbow`   | full color wheel spread around the ring, rotating       | auto-hue |
| `breathe`   | solid color pulsing in brightness on a sine             | Color · palette |
| `colorloop` | whole ring one hue, slowly cycling through the wheel    | auto-hue |
| `theater`   | lit pixels with a dark gap, marching (theater chase)    | Color · palette |
| `scan`      | short bar sweeps back and forth with a trail (Cylon)    | Color · palette |
| `running`   | sine peaks of the color sliding around the ring         | Color · palette |
| `sine`      | sine bands of the color drifting                        | Color · palette |
| `gradient`  | scrolling blend between the two colors                  | Color + Color2 · palette |
| `sinelon`   | moving dot with a fading trail and shifting hue         | auto-hue |
| `twinkle`   | random pixels light then fade out                       | auto-hue |
| `sparkle`   | dim base color with one white spark that jumps          | Color · palette |
| `fire`      | Fire2012 1D flame (heat diffusion + sparks)             | heat palette · palette |
| `candle`    | warm global flicker                                     | Color · palette |
| `meteor`    | bright head sweeping the ring, random-decay trail       | Color · palette |
| `bouncing`  | a few balls bouncing under gravity                      | Color · palette |
| `wipe`      | color-wipe from one end, alternating the two colors     | Color + Color2 · palette |
| `dualscan`  | two short bars sweeping the ring (one per color)        | Color + Color2 · palette |
| `juggle`    | several sine dots of different colors, fading trails    | auto-hue |
| `multicomet`| several comets chasing at different speeds              | auto-hue |
| `glitter`   | rainbow base with random white sparks                   | auto-hue |
| `dissolve`  | pixels randomly flip color↔color2, hold, then reverse   | Color + Color2 · palette |
| `ripple`    | expanding rings from random centers, decaying           | auto-hue |
| `drip`      | droplets fall and splash                                | Color · palette |
| `lightning` | random bright strikes over darkness                     | white · palette |
| `fireworks` | random colored bursts that fade                         | auto-hue |
| `plasma`    | interfering sine waves through the color wheel          | auto-hue |
| `heartbeat` | double-pulse "lub-dub" brightness                       | Color · palette |
| `strobe`    | brief full-strip flashes                                | Color · palette |
| `police`    | alternating red / blue halves                           | red/blue |
| `chase`     | bright dot(s) running over a dim background             | Color + Color2 · palette |
| `railway`   | alternate pixels swap the two colors, with a shimmer    | Color + Color2 · palette |
| `pacifica`  | layered scrolling ocean with whitecaps                  | built-in ocean · palette |
| `aurora`    | drifting green/purple curtains                          | built-in aurora · palette |
| `pride`     | flowing rainbow with brightness waves                   | rainbow |
| `colorwaves`| pride, but colored from the active palette              | auto-hue |
| `bpm`       | palette sweep pulsed by a beat                          | auto-hue |
| `ball`      | smooth blob tracking the sand ball's angle over a background | Color + Color2 + Size/Direction/Align |

**WLED effects** (`$LED/Effect=<name>`, firmware with `"LED/Palettes"` in `/sand_settings`):
114 more, ported from WLED v0.15.3 (`FluidNC/src/WledFx/`; names are WLED's,
lowercased with `_`). Speed and Intensity mean what WLED's two sliders mean for each; WLED's
extra sliders/checkboxes run at the effect's WLED default; Color = WLED's color 1, Color2 =
its color 2 (WLED's default is black: set Color2 `000000` for WLED's look), and
`$LED/Palette=default` is WLED's Default palette. Not ported: the audio-reactive effects (no
microphone), Scrolling Text (fonts), and WLED 0.16's particle-system effects (heap).

1D (83): `blink` `wipe_random` `random_colors` `sweep` `dynamic` `fade` `theater_rainbow` `saw` `dissolve_rnd` `sparkle_dark` `sparkle_plus` `strobe_rainbow` `strobe_mega` `blink_rainbow` `android` `chase_random` `chase_rainbow` `chase_flash` `chase_flash_rnd` `rainbow_runner` `colorful` `traffic_light` `sweep_random` `chase_2` `stream` `scanner` `lighthouse` `rain` `tetrix` `fire_flicker` `loading` `rolling_balls` `fairy` `two_dots` `fairytwinkle` `running_dual` `chase_3` `tri_wipe` `tri_fade` `icu` `scanner_dual` `stream_2` `oscillate` `palette` `fill_noise` `noise_1` `noise_2` `noise_3` `noise_4` `colortwinkles` `lake` `meteor_smooth` `twinklefox` `twinklecat` `halloween_eyes` `solid_pattern` `solid_pattern_tri` `spots` `spots_fade` `fireworks_starburst` `fireworks_1d` `sinelon_dual` `sinelon_rainbow` `popcorn` `percent` `ripple_rainbow` `candle_multi` `solid_glitter` `sunrise` `phased` `twinkleup` `noise_pal` `phased_noise` `flow` `chunchun` `dancing_shadows` `washing_machine` `blends` `tv_simulator` `dynamic_smooth` `perlin_move` `flow_stripe` `wavesins`

2D (31, drawn on a 16x16 matrix; the strip shows its outline -- a ring its inscribed
circle, a rectangle its border): `rotozoomer` `spaceships` `crazy_bees` `ghost_rider` `blobs` `drift_rose` `distortion_waves` `noise2d` `firenoise` `squared_swirl` `dna` `matrix` `metaballs` `pulser` `drift` `sun_radiation` `colored_bursts` `julia` `game_of_life` `tartan` `polar_lights` `lissajous` `frizzles` `plasma_ball` `hiphotic` `sindots` `dna_spiral` `black_hole` `soap` `octopus` `waving_cell`

`Brightness` is a master scale applied over whatever the effect produces.
`Speed` and `Intensity` mirror **WLED's two effect sliders** (checked against WLED
v16.0.1 `FX.cpp`): an effect responds to `Intensity` exactly when WLED shows its
intensity slider, with WLED's meaning and direction, and the labels below are WLED's
(the app shows them). Counts are scaled to fit a ~50-LED ring. 128 keeps each effect's
previous look except where WLED's behaviour differs: scan/dualscan draw a short bar,
sparkle holds its spark, lightning waits seconds between strikes, dissolve holds
before reversing, railway swaps its colors and plasma dims its troughs. Effects not listed ignore
`Intensity` (`off` `static` `breathe` `sparkle` `strobe` `police` `pride` `bpm`, and
`ball`'s blob — an animated `ball` background uses it as in its own row), and `Speed`
is plain animation speed unless the table says otherwise.

| Effect | Speed | Intensity (higher =) |
|--------|-------|----------------------|
| `rainbow` | | Size: more, smaller rainbows round the ring (1 at 128) |
| `colorloop` | | Saturation: below 128 washes toward white |
| `theater` | | Gap size: wider dark gap between lit LEDs (1–5) |
| `scan` `dualscan` | | # of dots: a wider bar |
| `running` | | Wave width: more, narrower waves |
| `sine` | | Scale: more, narrower bands |
| `gradient` | | Spread: a wider blend from Color to Color2 |
| `sinelon` | | Trail: a *shorter* trail (WLED fades faster; 255 = bare dot) |
| `multicomet` | | Fade: shorter tails |
| `meteor` `juggle` | | Trail: longer trail |
| `twinkle` | how fast sparks fade | more sparks |
| `glitter` | | more sparks |
| `sparkle` | how often the spark jumps (10–520 ms) | — |
| `fire` | Cooling: shorter flames | Spark rate: taller flames |
| `candle` | flicker rate | deeper flicker (0 = steady) |
| `bouncing` | Gravity | # of balls (1–5) |
| `drip` | Gravity | # of drips (1–4) |
| `ripple` | | Wave #: more rings at once (1–5) |
| `dissolve` | Repeat speed: reverses sooner | Dissolve speed |
| `wipe` | | softer wipe front |
| `lightning` | shorter gaps between strikes (~10 s average at the default 50) | more flashes per strike |
| `fireworks` | — (ignored; WLED hides it) | Frequency |
| `plasma` | plain speed (not WLED's Phase) | brighter: shallower dark troughs |
| `heartbeat` | | shorter, sharper beats |
| `chase` | | Width of the running block |
| `railway` | | Smoothness: the colour swap cross-fades longer |
| `pacifica` | | Angle: tighter, choppier waves |
| `aurora` | | more curtains |
| `colorwaves` | | Hue: more of the palette across the ring |

### Live control while a pattern is running

The `$LED/*` settings above are **idle-or-paused-gated** — they are accepted at
Idle/Alarm and while the table is PAUSED (`Hold`, since v0.1.18-rc3), but sending one
while the table is actually moving returns `Error: Command requires idle state`
(FluidNC blocks NVS/flash writes mid-motion). "Moving" includes the brief
deceleration ramp right after a pause: pause-tolerant settings are accepted
only once the hold has fully stopped the motors (~a quarter second) — retry
on `IdleError` if you write immediately after `/sand_pause`. Use `/sand_led` (or `$Sand/Led`)
for live control instead: it applies in memory immediately (no flash write) and
is persisted to NVS automatically when the table next returns to idle.

```bash
# Works any time, including mid-pattern.
#   keys: effect palette color color2 brightness speed intensity direction align size bg fgbright bgbright
curl "$B/sand_led?effect=fire&palette=ocean&brightness=120"
curl "$B/sand_led?effect=twinkle&intensity=220"   # denser twinkles
curl "$B/sand_led?color=FF0000&speed=80"
# command form (same behavior), space-separated key=value:
curl "$B/command?plain=\$Sand/Led=effect=plasma%20palette=lava"
```

The **`ball`** effect is a smooth glowing blob that follows the sand ball's angle
over a background colour. Tune it live while a pattern runs:
```bash
curl "$B/sand_led?effect=ball"
curl "$B/sand_led?color=FF0000&fgbright=255"   # blob colour + blob brightness (0..255)
curl "$B/sand_led?color2=000020&bgbright=60"   # solid background colour + its own brightness
curl "$B/sand_led?bg=plasma"                   # animated background sub-effect (or 'static'=solid color2, 'off'=black)
curl "$B/sand_led?size=6"                      # 1..200 - glow size (how big the follow blob is)
curl "$B/sand_led?speed=200"                   # tracking smoothness: low=smoother/laggier, high=snappier
curl "$B/sand_led?direction=ccw"               # cw|ccw — flip if the blob moves opposite the ball
curl "$B/sand_led?align=120"                   # 0..359 degrees — rotate the blob onto the ball
```
Motion is sub-pixel/anti-aliased. Background can be a solid colour (`bg=static` +
`color2`) or any effect (`bg=rainbow|fire|plasma|...`) rendered behind the blob.
Blob (`fgbright`) and background (`bgbright`) brightness are independent; master
`$LED/Brightness` scales the whole strip. All persist to NVS when set at idle
(`$LED/Color`/`Color2`/`BallSize`/`BallBg`/`BallBright`/`BallBgBright`/`Direction`/`Align`).

`/sand_status`'s `led` object reflects the live value during a run. A live
choice set mid-run is saved to the matching `$LED/*` setting on the return to
idle, so it survives the next reboot.

```bash
# Motion-reactive (override the manual effect by machine state; none = don't override)
curl "$B/command?plain=\$LED/RunEffect=fire"     # while Run/Jog/Home
curl "$B/command?plain=\$LED/IdleEffect=breathe" # while Idle/Hold
#   values: none | <any effect name from the table above>
curl "$B/command?plain=\$LED/IdleEffect=none"    # stop overriding while idle

# Turn the LEDs off after N minutes with nothing playing (0 = never, max 1440)
curl "$B/command?plain=\$LED/IdleTimeout=30"
#   counts while Idle (a playlist's between-patterns pause too); a paused pattern holds it;
#   any /sand_led write (or a pattern starting) lights them again and restarts the timer
```

A hook set to `off` keeps the strip dark for as long as the table is in that state —
that is the usual reason for "the LEDs won't turn on any more". Setting an effect
(`$Sand/Led=effect=…` / `$LED/Effect=…`) beats the hook until the table next starts or
stops moving, so manual control always works; `=none` clears the hook for good. Check
which one is winning:

```bash
curl -s "$B/sand_status" | python3 -c 'import json,sys; d=json.load(sys.stdin)["led"]; print(d)'
#   {"effect": "rainbow", "active": "off", "override": "idle", "brightness": 40}
#   active  = what the strip is really showing
#   override= "idle"/"run" (a state hook), "quiet" (Still Sands) or "timeout"
#             ($LED/IdleTimeout); absent = nothing
curl -s "$B/sand_settings" | grep -i 'LED/IdleEffect\|LED/RunEffect\|Sands/'
```

---

## Playlists

```bash
curl "$B/command?plain=\$Playlist/Run=evening"   # /playlists/evening.txt
curl "$B/command?plain=\$Playlist/Skip"          # skip whole item -> next item, NO pause (skipping a clear skips its pattern too)
curl "$B/command?plain=\$Playlist/Stop"          # stop after current pattern
curl "$B/command?plain=\$Playlist/List"          # folder listing + active position
```

### Playlist / quiet-hours settings (NVS)

```bash
curl "$B/command?plain=\$Playlist/Mode=loop"                 # single | loop
curl "$B/command?plain=\$Playlist/Shuffle=ON"               # ON | OFF
curl "$B/command?plain=\$Playlist/PauseTime=30"             # seconds between patterns
curl "$B/command?plain=\$Playlist/PauseFromStart=ON"        # measure cadence from start
curl "$B/command?plain=\$Playlist/ClearPattern=adaptive"    # none|adaptive|in|out|sideway|random (adaptive picks in/out, never sideway)
curl "$B/command?plain=\$Playlist/ClearIn=/patterns/clear_from_in.thr"    # clear-from-in file; empty = config default
curl "$B/command?plain=\$Playlist/ClearOut=/patterns/clear_from_out.thr"  # clear-from-out file; empty = config default
curl "$B/command?plain=\$Playlist/ClearSpeed=800"          # feed (motor mm/min) for clear moves; 0 = use $THR/Feed
curl "$B/command?plain=\$Playlist/AutoHome=10"              # home every n patterns (0=off; honors $Sand/HomingMode + ThetaOffset)
curl "$B/command?plain=\$Playlist/Autostart=evening"       # auto-run /playlists/evening.txt on boot
curl "$B/command?plain=\$Playlist/Autostart="             # (empty) disable auto-play on boot
#   Autostart fires once per boot, and only after a SUCCESSFUL home (Idle alone is not
#   enough: with must_home false the table boots Idle with its position unknown). The
#   boot home normally comes from startup_line0; if none arrives within ~5 s of unhomed
#   Idle, auto-play requests one itself (honoring $Sand/HomingMode). The boot run uses its
#   OWN params (independent of the manual-run Playlist/* above); defaults loop/OFF/0/OFF/none:
curl "$B/command?plain=\$Playlist/AutostartMode=loop"             # single | loop
curl "$B/command?plain=\$Playlist/AutostartShuffle=ON"           # ON | OFF
curl "$B/command?plain=\$Playlist/AutostartPause=60"             # seconds between patterns
curl "$B/command?plain=\$Playlist/AutostartPauseFromStart=OFF"   # ON | OFF
curl "$B/command?plain=\$Playlist/AutostartClear=adaptive"       # none|adaptive|in|out|sideway|random

# Still Sands quiet hours (needs a set clock / time: config section)
curl "$B/command?plain=\$Sands/Enabled=ON"
curl "$B/command?plain=\$Sands/Slots=21:00-08:00@daily"     # HH:MM-HH:MM@days,... (days: daily|weekdays|weekends|mon,tue,...)
curl "$B/command?plain=\$Sands/LedOff=ON"                   # turn LEDs off during quiet hours (works headless/idle)
curl "$B/command?plain=\$Sands/FinishPattern=OFF"           # ON=finish current pattern then pause (default); OFF=hold mid-pattern, resume after
```

## Clock (quiet hours need a set clock)

```bash
curl "$B/sand_time"                                # {epoch, synced, local, tz}; also in /sand_status.time
curl "$B/sand_time?epoch=$(date +%s)"              # app auto-sync: push the current unix time
curl "$B/sand_time?tz=ICT-7"                       # set + persist POSIX timezone (empty = config time:tz)
#   tz is safe mid-run: applied immediately, NVS write deferred to the return to idle.
#   config.yaml `time:` section sets ntp/server/tz; $Time/Show, $Time/Set=<epoch>, $Time/Zone=<POSIX> also work.
```

---

## Files

```bash
# Fetch a pattern/playlist (for in-app preview)
curl "$B/sd/patterns/star.thr"
curl "$B/sd/playlists/evening.txt"

# Big files (preview-bundle shards): pull in ranged chunks (≤256 KB) so the
# single-threaded server can serve status polls between chunks. 206 + Content-
# Range per chunk; a transfer may be cut short below ~12 KB free heap — verify
# length/hash and retry.
curl -r 0-262143 "$B/sd/patterns/previews/shard-0.zip" -o part0.bin

# List one directory level (non-recursive; dirs have "size":-1).
# Optional pagination: <path>|<offset>|<limit> — "count" in the reply is the
# directory's total entry count, so |0|0 is a cheap count-only probe.
# Entries come in directory order. (Serial: $SD/ListJSON=..., $LocalFS/ListJSON=...)
curl "$B/command?commandText=%24SD/ListJSON=/patterns"
curl "$B/command?commandText=%24SD/ListJSON=/patterns%7C100%7C50"   # entries 100-149

# Upload to the SD card (multipart): the multipart FILENAME carries the full
# destination path (a `path` arg is IGNORED — a bare filename lands at /);
# field <name>S = size, field <name> = bytes, both named with that full path.
curl -F "/patterns/my.thrS=$(wc -c < my.thr)" \
     -F "/patterns/my.thr=@my.thr;filename=/patterns/my.thr" "$B/upload"

# Delete an SD file. An action answers WITHOUT a directory listing (add
# &list=yes to get one, capped at 100 entries + "truncated":"true"); firmware
# before v0.2.1 listed the whole folder after every action, which on the
# ~2000-entry /patterns tree was an out-of-memory panic -- pass &dontlist=yes
# when talking to those.
curl "$B/upload?path=/patterns&action=delete&filename=my.thr"

# Upload to the on-board flash / littlefs (e.g. config.yaml)
curl -F "path=/" -F "config.yamlS=$(wc -c < config.yaml)" \
     -F "config.yaml=@config.yaml;filename=config.yaml" "$B/files"

# Generate previews + manifest + a zip (Dune-Weaver-style .webp thumbnails):
#   python3 tools/gen_previews.py /path/to/patterns --out export/
#   -> export/index.json, export/cached_images/<pattern>.thr.webp, export/previews.zip
#   (needs Pillow: pip install Pillow). Then upload export/index.json as below.

# Or just (re)generate + push the manifest (/patterns/index.json) that
# /sand_patterns serves.  Run from the patterns root (or the SD mounted on a Mac):
#   full recursive .thr list, paths relative to /patterns, as a JSON array.
python3 -c 'import os,json; \
  fs=[os.path.relpath(os.path.join(d,f),".").replace(os.sep,"/") \
      for d,ds,fns in os.walk(".") if (ds.__setitem__(slice(None),[x for x in ds if x!="cached_images" and not x.startswith(".")]) or True) \
      for f in fns if f.lower().endswith(".thr") and not f.startswith(".")]; \
  fs.sort(key=str.lower); open("/tmp/index.json","w").write(json.dumps(fs,ensure_ascii=False,separators=(",",":")))'
curl -F "path=/patterns" -F "/patterns/index.jsonS=$(wc -c < /tmp/index.json)" \
     -F "f=@/tmp/index.json;filename=/patterns/index.json;type=application/json" "$B/upload"
```

Upload/file-op failures return a real HTTP error (503 fs-inaccessible, 507 no space,
500 other) with `error:{code,message}` in the JSON — see API.md "File-op errors".
Uploads (`/upload`, `/files`) are refused with `409 busy: the table is running` while a
pattern runs, is paused, homes or jogs (since v0.2.8), before the body is read: the client
may see a connection reset instead. Stop the table first.
`fopen` won't create directories: `createdir` first when uploading into a new subfolder
(`curl "$B/upload?action=createdir&filename=sub&path=/patterns"`).

---

## System

```bash
# OTA firmware update (rejected with 409 while a pattern runs; works in Alarm)
curl "$B/updatefw"                        # probe: {"status":"ready"|"busy","fw":"<version>","mcu":"esp32"|"esp32s3"}
#   flash the image matching "mcu" (esp32-firmware.bin / esp32s3-firmware.bin): a
#   wrong-MCU image uploads fully and only fails at the final chip-ID check.
curl -F "firmware.binS=$(wc -c < .pio/build/sandtable/firmware.bin)" \
     -F "firmware.bin=@.pio/build/sandtable/firmware.bin;filename=firmware.bin" "$B/updatefw"
#   "status":"ok" -> board reboots ~1s later; poll /sand_status until uptime resets,
#   then check its "fw" field shows the new version.

curl "$B/command?plain=\$Bye"             # reboot (board needs ~25-30s to rejoin WiFi)
curl "$B/command?plain=\$/macros/startup_line0"   # read a config value at runtime
#   NOTE: $/path=value runtime changes are NOT persisted; edit config.yaml to persist.
```

---

## Lock (API password, off by default)

When `$Sand/Password` is set, **control** routes need the key (`?key=` or an
`X-Sand-Key` header) and answer **401** without it; **reads stay open**
(`/sand_status`, `/sand_patterns`, logs, `/wifi_status`, file downloads). HTTP is
the only network control surface (no telnet, no espota). Serial over USB is never
gated — that's the recovery path. Full route
split: API.md → "Security / constraints".

```bash
curl "$B/command?plain=\$Sand/Password=hunter2"   # set (idle or paused; last open call)
curl "$B/sand_home?key=hunter2"                   # key as query arg
curl -H "X-Sand-Key: hunter2" "$B/command?plain=\$Sand/Status"   # key as header
curl "$B/command?plain=\$Sand/Password=&key=hunter2"             # clear the lock
# forgot it? over USB serial: $Sand/Password       (prints it; or =...  to reset)
```

---

## WiFi setup / modes

Two modes, keyed off `$WiFi/Mode`: **STA>AP** (default: join home WiFi; on failure
fall back to the `DuneWeaver-<MAC4>` hotspot, password `12345678`, which serves a **captive
setup portal** at `http://192.168.0.1/`) and **AP** ("standalone": the hotspot IS the
product — the app joins it and drives the API at `192.168.0.1`; captive probes answer
"online" so phones stay put). See API.md → "WiFi onboarding / setup portal".

```bash
curl "$B/wifi_status"        # {"mode":"sta"|"fallback"|"standalone","sta_ssid":..,"ap_ssid":..,
                             #  "fail":"<why this boot's join failed>"|""}
curl "$B/wifi_scan"          # {"status":"scanning"} -> poll ~1.5s -> {"status":"ok","aps":[
                             #  {"ssid":..,"rssi":..,"secure":0|1}]}; ?rescan=1 forces fresh
# Set home-WiFi credentials (POST body, so any password chars are safe) and reboot:
curl -X POST -d "ssid=MyNetwork" -d "password=hunter2秘密" "$B/wifi_save"
#   -> {"status":"ok","reboot":1}; join fails -> hotspot returns, /wifi_status shows why
#   -> 503 {"status":"busy"} while not Idle: stops a running pattern/playlist; retry ~2s
# Switch to standalone hotspot mode (live from the AP; reboots if sent from the LAN):
curl -X POST "$B/wifi_standalone"
curl "$B/"                   # the portal page (root, every mode; also at /wifi)
curl "$B/help"               # plain-text API map (moved off root in v0.1.8)
# Old-school (also what the USB installer uses over serial):
curl "$B/command?plain=\$Sta/SSID=MyNetwork"      # then $Sta/Password=..., then $Bye
curl "$B/command?plain=\$WiFi/Mode=STA>AP"        # or =AP for standalone
```

**Losing home WiFi no longer needs a power cycle.** A dropped link is retried by the
table itself (at Idle or as a pattern finishes — never mid-draw). If the network is
still gone after `$WiFi/ApFallbackMin` minutes, the `DuneWeaver-<MAC4>` setup hotspot comes
up *without rebooting* while the station keeps probing every 5 min; when the home
network returns the table rejoins and the hotspot disappears on its own. A table that
boots while its saved network is missing gets the same hotspot-plus-probes right away.

```bash
curl "$B/command?plain=\$WiFi/ApFallbackMin"      # minutes down before the hotspot rises
curl "$B/command?plain=\$WiFi/ApFallbackMin=10"   # default 10; 0 = never raise it
```

### Network protection

```bash
curl "$B/command?plain=\$Net/FilterStats"   # passed/dropped per class, emergency drops, rx frames, failed allocs
curl "$B/command?plain=\$Net/Filter=OFF"    # NVS, default ON: rate-limits pings/scans/UDP noise (Idle only)
```

The table also watches its own link: 60 s with no frames while "connected" → ARP the
gateway → reconnect → restart (logged as `WiFi: …`). One panic reboots into the real
config; only a second panic in a row falls back to Test Drive.

### Renaming the table

`$Hostname` is the table's name on the network: `<name>.local`, the DHCP name the
router lists, and `hostname` in `/sand_status` (which is what the app labels the
table with). Letters, digits and `-` only, 1..32 chars.

```bash
curl "$B/command?plain=\$Hostname"                # what the table is called now
curl "$B/command?plain=\$Hostname=LivingRoom"     # rename it (idle-gated: not mid-pattern)
```

The new name is live immediately for `/sand_status` and for `LivingRoom.local`; the
**router** keeps showing the old name until the next reboot, because the DHCP lease
carries the name it was taken out under.

`hostname:` in config.yaml is the table's **factory name** — the default `$Hostname`
falls back to when you have never renamed it (`DWMP`, `DWPro`, `DWGold` in the stock
configs). A rename is stored in NVS and wins over it from then on; renaming the table
back to the config.yaml name returns it to that default. With **no** `hostname:` in
config.yaml the factory name is per-board — `duneweaver-<last 2 MAC bytes>`, e.g.
`duneweaver-4b90` — so two unnamed tables on one LAN don't both answer to
`duneweaver.local` and show up as the same table in the app. The setup hotspot is
named the same way (`DuneWeaver-4B90`, `$AP/SSID` to override). *(Before v0.1.18 the
config.yaml key overrode `$Hostname` instead: a rename was accepted and stored but
then ignored on every boot, so every table stayed stuck on its config name.)*

### Turning discovery off

```bash
curl "$B/command?plain=\$MDNS/Enable"             # ON / OFF
curl "$B/command?plain=\$MDNS/Enable=OFF"         # takes effect at once; the table is IP-only
curl "$B/command?plain=\$MDNS/Enable=ON"          # and back, no reboot either way
```

*(Before v0.1.19 `OFF` only took effect on the next reboot: it left a running
responder answering queries **and** switched off the heap guard that sheds it under
pressure — strictly worse than leaving mDNS on. Always reboot after setting it on
v0.1.18 and earlier.)*

Kills `<name>.local` and the service browse the app uses to find tables; **every HTTP
route keeps working by IP**. Worth reaching for if a table reboots on a busy network
while reachable fine in hotspot mode — the responder can only answer ~10 queries/sec,
and something browsing harder than that used to take the board down (fixed in v0.1.18,
which pauses the responder instead; `OFF` is still the way to rule it out entirely).
The firmware may pause discovery on its own under memory pressure — look for
`mDNS off: only N bytes free` in the log. That is the guard working, not a fault.

---

## Live status

No stream: poll `/sand_status` (~1 Hz; see POLLING.md). The table has no WebSocket.
App rule of thumb: read via `/sand_*`, act via `/command` + `/sand_*` routes, fetch
files via `/sd/...` (all stateless/multi-client).

---

## ⚠️ Don't

- **`$SD/List=/patterns`** — the recursive listing of that tree **hangs the web
  server** (needs a physical reset). Use `/sand_patterns` instead.
- **Raw realtime/control bytes in the `/command` query** (e.g. `%9F`, `%18`) — a
  high byte breaks the URL parser and **wedges the single-threaded web server**.
  Use the dedicated routes (`/sand_stop`, `/sand_pause`, `/sand_feed`).
