#!/usr/bin/env python3
"""Soak-test harness: hammer a table with concurrent load and watch for the
failures that short test suites can't see - panics, silent reboots, heap
decay, and server wedges.

    python3 soak/soak.py --profile torture                 # 10-min release gate
    python3 soak/soak.py --profile household --hours 24    # optional long soak

The torture profile is THE pre-release integration test: 10 minutes, exit
code 0/1. It compresses ~a day of household events into the window - feed
override 200% so several patterns COMPLETE naturally (a different job-stack
transition than an abort), alternating with mid-pattern stops:
  - 5 status pollers at 2-3 Hz         (the app's steady state, multiplied)
  - pattern cycling: odd runs stopped after 20 s, even runs allowed to finish
    (bounded 110 s); 25% start with clear=adaptive
  - /wifi_scan every 45 s, /sand_led write every 12 s, pause/resume every 45 s
  - a 20 s client-abort storm every 2.5 min
  - mDNS queries: 6/s steady (under the responder's ~10/s answer ceiling) with
    a 60/s burst for 15 s every 90 s (twice the rate that panicked a v0.1.17
    board), sent unicast to port 5353 so the LAN is not sprayed
  - verdict: any reboot/panic/wedge alert, plus start-vs-end heap_largest
    decay >25% (catches per-operation leaks without wall-clock time)
Feed override and motion are restored/stopped, and the LEDs switched off,
when the gate ends.

The household profile is a gentle 1x load for optional long qualification
runs (new subsystem, framework bump) - not part of the release path.

Telemetry (once a minute -> <outdir>/telemetry.jsonl) and events
(<outdir>/events.log). ALERT lines mean act: a reboot was observed
(bootlog + coredump snapshots are saved next to the log), last_reset went
panic/task_wdt/brownout, heap decayed past thresholds, or the server
stopped answering for >90 s. Exit code 1 if any ALERT fired.

Stdlib only; stop with Ctrl-C / SIGTERM (writes a final summary).
"""

import argparse
import json
import os
import random
import signal
import socket
import statistics
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request

STOP = threading.Event()
ALERTS = []

# Panic classes are mostly event-coupled (races per job transition, leaks per
# operation), not time-coupled - so the release gate compresses a day of
# household events into ~15 min instead of running for a day.  "household" is
# the long qualification profile for structural changes (new subsystem,
# framework bump); "torture" is the pre-release gate.
PROFILES = {
    "household": dict(pollers=(0.9, 1.0, 1.1), scan_s=300, led_s=120,
                      pattern_hold_s=0,     # patterns run to completion
                      complete_wait_s=0, feed_pct=0,
                      start_wait_s=75,      # how long to wait for motion to begin
                      chaos_s=600, storm_s=0, telemetry_s=60,
                      # ambient Bonjour chatter, comfortably under the ceiling
                      mdns_qps=2, mdns_burst_qps=0,
                      mdns_burst_every_s=0, mdns_burst_len_s=0),
    # The pre-release gate: 10 minutes, feed override 200% so several patterns
    # COMPLETE inside the window (natural pattern->next is a different
    # job-stack path than an abort), alternating with mid-pattern stops.
    "torture":   dict(pollers=(0.3, 0.35, 0.4, 0.5, 0.6), scan_s=45, led_s=12,
                      pattern_hold_s=20,    # abort cycles: stop after 20s
                      complete_wait_s=110,  # completion cycles: bounded wait
                      feed_pct=200,
                      start_wait_s=75,      # a multi-MB .thr can take ~50s to
                                            # open+translate off the SD before
                                            # motion begins; poll, don't one-shot
                      chaos_s=45, storm_s=150, telemetry_s=20,
                      # Steady chatter under the ~10/s answer ceiling, plus
                      # bursts that blow well through it.  60/s is twice the
                      # rate that panicked a v0.1.17 board outright, so a run
                      # that survives proves the shed guard, and a regression
                      # that removes it reboots the table inside one burst.
                      mdns_qps=6, mdns_burst_qps=60,
                      mdns_burst_every_s=90, mdns_burst_len_s=15),
}


def now_iso():
    return time.strftime("%Y-%m-%d %H:%M:%S")


class Soak:
    def __init__(self, base, outdir, profile):
        self.base = base.rstrip("/")
        self.p = PROFILES[profile]
        self.profile = profile
        self.outdir = outdir
        os.makedirs(outdir, exist_ok=True)
        self.events = open(os.path.join(outdir, "events.log"), "a", 1)
        self.telemetry = open(os.path.join(outdir, "telemetry.jsonl"), "a", 1)
        self.last_ok = time.time()  # any successful request, any thread
        self.counters = {"requests": 0, "failures": 0, "patterns": 0,
                         "scans": 0, "led": 0, "pauses": 0, "reboots": 0,
                         "storm_aborts": 0, "no_start": 0, "run_lost": 0,
                         "mdns": 0}
        self.lock = threading.Lock()
        self.patterns = []
        # A no-start can be a lost request (storm window), but a pattern that
        # never starts across the whole run is a firmware bug (e.g. the
        # spaced-filename truncation in $Sand/Run) — that fails the gate.
        self.no_start_names = set()
        self.started_names = set()
        self.heap_largest_samples = []

    def log(self, level, msg):
        line = f"{now_iso()} {level} {msg}"
        print(line, flush=True)
        self.events.write(line + "\n")
        if level == "ALERT":
            ALERTS.append(msg)

    def get(self, path, timeout=5):
        with self.lock:
            self.counters["requests"] += 1
        try:
            body = urllib.request.urlopen(self.base + path, timeout=timeout).read()
            self.last_ok = time.time()
            return body
        except Exception:
            with self.lock:
                self.counters["failures"] += 1
            return None

    def get_json(self, path, timeout=5):
        body = self.get(path, timeout)
        if body is None:
            return None
        try:
            return json.loads(body)
        except ValueError:
            self.log("WARN", f"non-JSON response from {path}")
            return None

    def command(self, plain, timeout=8):
        return self.get("/command?plain=" + urllib.parse.quote(plain, safe=""), timeout)

    # ---- load threads ---------------------------------------------------

    def poller(self, period):
        while not STOP.wait(period):
            self.get("/sand_status")

    def scanner(self):
        while not STOP.wait(self.p["scan_s"]):
            self.get("/wifi_scan?rescan=1")
            for _ in range(30):
                if STOP.wait(1.5):
                    return
                r = self.get_json("/wifi_scan")
                if r and r.get("status") == "ok":
                    self.counters["scans"] += 1
                    self.log("INFO", f"scan ok: {len(r['aps'])} networks")
                    break

    def led(self):
        effects = ["rainbow", "breathe", "plasma", "fire", "pacifica", "aurora", "static"]
        while not STOP.wait(self.p["led_s"]):
            e = random.choice(effects)
            b = random.randint(30, 180)
            if self.get(f"/sand_led?effect={e}&brightness={b}") is not None:
                self.counters["led"] += 1

    def mdns(self):
        # Inbound mDNS is a first-class load, not background noise.  The
        # responder answers at most ~10 queries/sec -- IDF's
        # _mdns_scheduler_run() dispatches exactly ONE queued response per
        # 100 ms timer tick onto an unbounded tx queue -- so above that the
        # backlog walks the heap to zero and, through v0.1.17, panicked the
        # board (measured: 15/s lost 30 KB in 20 s, 30/s rebooted it).  Nothing
        # else in this harness sends a single mDNS packet, which is exactly why
        # that shipped and why the gate never caught it.
        #
        # Steady rate stays under the ceiling (a table must survive ordinary
        # Bonjour chatter indefinitely); the bursts blow through it and must be
        # absorbed by the heap-floor shed in Mdns::poll() rather than a reboot.
        # Sent UNICAST to the table's port 5353 -- a soak run has no business
        # spraying the whole LAN with multicast.
        host = urllib.parse.urlparse(self.base).hostname
        if not host or not self.p["mdns_qps"]:
            return
        # Only queries the table actually ANSWERS cost it anything; queries for
        # names it does not own are free, so ask for the ones it advertises
        # (no _telnet._tcp since telnet left the build: it would be free now).
        pkts = []
        for name, qtype in (("_services._dns-sd._udp.local", 12),
                            ("_http._tcp.local", 12)):
            q = b"".join(bytes([len(l)]) + l.encode() for l in name.split("."))
            pkts.append(struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + q + b"\x00"
                        + struct.pack(">HH", qtype, 1))

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        every = self.p["mdns_burst_every_s"]
        next_burst = time.time() + every if every else 0
        burst_until = 0
        i = 0
        while not STOP.is_set():
            now = time.time()
            if next_burst and now >= next_burst:
                burst_until = now + self.p["mdns_burst_len_s"]
                next_burst = now + every
                self.log("INFO", f"mDNS burst: {self.p['mdns_burst_qps']}/s for "
                                 f"{self.p['mdns_burst_len_s']}s")
            qps = self.p["mdns_burst_qps"] if now < burst_until else self.p["mdns_qps"]
            try:
                sock.sendto(pkts[i % len(pkts)], (host, 5353))
                self.counters["mdns"] += 1
            except OSError:
                pass  # transient send failure is not a table fault
            i += 1
            if STOP.wait(1.0 / qps):
                break

    def driver(self):
        # keep a pattern playing at all times; occasionally with a clear
        while not STOP.wait(5):
            st = self.get_json("/sand_status")
            if not st or st.get("running") or st.get("state") not in ("Idle",):
                continue
            p = random.choice(self.patterns)
            clear = " clear=adaptive" if random.random() < 0.25 else ""
            # Retry the Run itself when the request never lands.  The storm
            # windows deliberately shed /command (503 busy: low memory) and a
            # real client retries with backoff, so a lost request is load
            # behaving as designed -- not the board ignoring a command.  Only a
            # Run the board ACCEPTED and then failed to act on is a no-start;
            # counting a lost one made the "never started all run" alert fire on
            # any single shed request, because a pattern drawn at random from
            # ~1000 is almost never re-attempted inside one 10-minute gate.
            ack = None
            for _ in range(3):
                ack = self.command(f"$Sand/Run=/patterns/{p}{clear}")
                if ack is not None:
                    break
                if STOP.wait(2):
                    return
            if ack is None:
                with self.lock:
                    self.counters["run_lost"] += 1
                self.log("WARN", f"run request never accepted (shed/lost): {p}{clear}")
                continue
            # confirm it took; poll up to start_wait_s rather than a single fixed
            # check.  A large pattern (a 2.86MB .thr measured ~47s) can take tens
            # of seconds to open+translate off the SD before motion begins; a 15s
            # one-shot false-flagged such a file as a no-start, then it started
            # and hogged the rest of the gate (0 patterns, spurious FAIL).
            st = None
            start_deadline = time.time() + self.p["start_wait_s"]
            while time.time() < start_deadline:
                if STOP.wait(3):
                    return
                st = self.get_json("/sand_status")
                if st and st.get("running"):
                    break
            if st and st.get("running"):
                n = self.counters["patterns"] = self.counters["patterns"] + 1
                self.started_names.add(p)
                self.log("INFO", f"pattern {n}: {p}{clear}")
                hold = self.p["pattern_hold_s"]
                if not hold:
                    continue  # household: let it run; next Idle starts the next
                if n % 2:
                    # abort path: stop mid-pattern -> next (job-stack abort).
                    # Retry until it takes - a single lost request (storm
                    # window) otherwise leaves one pattern hogging the gate.
                    if STOP.wait(hold):
                        return
                    for _ in range(10):
                        self.get("/sand_stop")
                        if STOP.wait(2):
                            return
                        st = self.get_json("/sand_status")
                        if st and not st.get("running"):
                            break
                    else:
                        self.log("WARN", f"pattern {n} would not stop")
                else:
                    # completion path: at 200% feed short patterns finish here;
                    # natural end -> Idle is a different transition than abort.
                    # Bounded so one long pattern can't eat the gate.
                    end = time.time() + self.p["complete_wait_s"]
                    while time.time() < end and not STOP.is_set():
                        if STOP.wait(3):
                            return
                        st = self.get_json("/sand_status")
                        if st and not st.get("running"):
                            self.log("INFO", f"pattern {n} completed naturally")
                            break
                    else:
                        self.get("/sand_stop")
            else:
                self.counters["no_start"] += 1
                self.no_start_names.add(p)
                self.log("WARN", f"pattern did not start: {p}{clear}")

    def chaos(self):
        while not STOP.wait(self.p["chaos_s"]):
            st = self.get_json("/sand_status")
            if st and st.get("running") and not st.get("paused"):
                self.get("/sand_pause")
                if STOP.wait(10):
                    return
                self.get("/sand_resume")
                self.counters["pauses"] += 1

    def storm(self):
        # burst of client-aborted requests (the app's fetch timeouts): 20s of
        # 0.25s-timeout hammering.  Counted separately - these failures are
        # the load, not a finding.
        while not STOP.wait(self.p["storm_s"]):
            self.log("INFO", "abort-storm burst (20s)")
            end = time.time() + 20
            while time.time() < end and not STOP.is_set():
                try:
                    urllib.request.urlopen(self.base + "/sand_status", timeout=0.25).read()
                except Exception:
                    self.counters["storm_aborts"] += 1

    # ---- telemetry / verdict --------------------------------------------

    def snapshot_crash_evidence(self, tag):
        for path, name in (("/sand_bootlog", f"bootlog_{tag}.txt"),
                           ("/sand_coredump", f"coredump_{tag}.json")):
            body = self.get(path, timeout=10)
            if body is not None:
                with open(os.path.join(self.outdir, name), "wb") as f:
                    f.write(body)
                self.log("INFO", f"saved {name}")

    def telemetry_loop(self, hours):
        deadline = time.time() + hours * 3600 if hours else None
        prev_uptime = None
        baseline_reset = None
        while not STOP.wait(self.p["telemetry_s"]):
            if deadline and time.time() > deadline:
                self.log("INFO", "soak duration reached")
                STOP.set()
                break
            st = self.get_json("/sand_status", timeout=10)
            if st is None:
                if time.time() - self.last_ok > 90:
                    self.log("ALERT", "server unresponsive >90s (wedge?)")
                    self.last_ok = time.time()  # don't re-fire every minute
                continue
            rec = {k: st.get(k) for k in ("uptime", "state", "running", "file",
                                          "progress", "heap", "heap_min",
                                          "heap_largest", "sd_ok", "last_reset")}
            rec["ts"] = now_iso()
            rec.update(self.counters)
            self.telemetry.write(json.dumps(rec) + "\n")

            up, reset = st.get("uptime"), st.get("last_reset")
            if baseline_reset is None:
                baseline_reset = reset
            if prev_uptime is not None and isinstance(up, (int, float)) and up < prev_uptime - 5:
                self.counters["reboots"] += 1
                self.log("ALERT", f"REBOOT detected (uptime {prev_uptime} -> {up}, last_reset={reset})")
                self.snapshot_crash_evidence(f"reboot{self.counters['reboots']}")
            elif reset in ("panic", "task_wdt", "int_wdt", "brownout") and reset != baseline_reset:
                self.log("ALERT", f"last_reset changed to {reset}")
            prev_uptime = up

            hl, hfree = st.get("heap_largest"), st.get("heap")
            if isinstance(hl, int):
                self.heap_largest_samples.append(hl)
                # A single-sample fragmentation dip that self-recovers is
                # survivable by construction (nothing failed to allocate);
                # what predicts an OOM panic is SUSTAINED exhaustion - so a
                # transient is a WARN and two consecutive lows (or truly
                # exhausted total free heap) is the ALERT.
                low_streak = (len(self.heap_largest_samples) >= 2
                              and self.heap_largest_samples[-1] < 12000
                              and self.heap_largest_samples[-2] < 12000)
                if isinstance(hfree, int) and hfree < 12000:
                    self.log("ALERT", f"free heap nearly exhausted: {hfree}")
                elif low_streak:
                    self.log("ALERT", f"heap_largest sustained low: {self.heap_largest_samples[-2:]}")
                elif hl < 20000:
                    self.log("WARN", f"heap_largest low: {hl} (heap={hfree}, min={st.get('heap_min')})")

    def heap_trend_verdict(self):
        # Per-event leaks / fragmentation show as decay between the loaded
        # steady state and the end of the run.  Skip the first samples: on a
        # freshly booted board they capture the pristine pre-load heap, and
        # the one-time transition to the loaded plateau reads as a huge fake
        # "decay" (bit us: 43k boot-fresh -> 19k plateau, flat thereafter).
        s = self.heap_largest_samples
        if len(s) < 12:
            return
        first, last = statistics.median(s[4:7]), statistics.median(s[-3:])
        if last < first * 0.75:
            self.log("ALERT", f"heap_largest decayed {first} -> {last} over the run (leak/fragmentation?)")
        else:
            self.log("INFO", f"heap trend ok: heap_largest {first} -> {last} (loaded steady state)")

    def run(self, hours):
        pats = self.get_json("/sand_patterns", timeout=15)
        if not pats:
            self.log("ALERT", "could not fetch pattern manifest; aborting")
            return 1
        self.patterns = [p for p in pats if p.endswith(".thr")]
        st = self.get_json("/sand_status")
        self.log("INFO", f"soak start [{self.profile}]: base={self.base} "
                         f"fw={st.get('fw') if st else '?'} "
                         f"uptime={st.get('uptime') if st else '?'} patterns={len(self.patterns)} "
                         f"hours={hours or 'unbounded'}")

        if self.p["feed_pct"]:
            # The gate owns the table: whatever was playing (a leftover
            # pattern would hog the whole window) is stopped so the driver
            # can cycle patterns from the first minute.  Then wait for a
            # settled Idle before starting the clock - launching 17 s after
            # a reboot (mid boot-auto-home, boot-pristine heap) both blocks
            # the driver and poisons the heap-trend baseline.
            self.get("/sand_stop")
            settled = False
            for _ in range(60):
                if STOP.wait(2):
                    return 1
                st = self.get_json("/sand_status")
                if st and st.get("state") == "Idle" and not st.get("running"):
                    settled = True
                    break
                self.get("/sand_stop")
            if not settled:
                self.log("ALERT", "table never settled to Idle before the gate; aborting")
                return 1
            self.get(f"/sand_feed?pct={self.p['feed_pct']}")
            self.log("INFO", f"feed override {self.p['feed_pct']}% for the gate")

        threads = [threading.Thread(target=self.poller, args=(p,), daemon=True)
                   for p in self.p["pollers"]]
        threads += [threading.Thread(target=f, daemon=True)
                    for f in (self.scanner, self.led, self.driver, self.chaos, self.mdns)]
        if self.p["storm_s"]:
            threads.append(threading.Thread(target=self.storm, daemon=True))
        for t in threads:
            t.start()

        try:
            self.telemetry_loop(hours)
        except KeyboardInterrupt:
            pass
        STOP.set()
        if self.p["feed_pct"]:  # leave the table idle at normal speed, LEDs off
            self.get("/sand_stop")
            self.get("/sand_feed?d=reset")
            time.sleep(1)  # let an in-flight led() write land first
            self.get("/sand_led?effect=off")
            self.log("INFO", "LEDs off for the end of the gate")
        self.heap_trend_verdict()
        never = sorted(self.no_start_names - self.started_names)
        if never:
            self.log("ALERT", f"{len(never)} pattern(s) never started all run: "
                              + ", ".join(never[:5])
                              + ("..." if len(never) > 5 else ""))
        c = self.counters
        verdict = "FAIL" if ALERTS else "CLEAN"
        self.log("INFO", f"soak end [{verdict}] [{self.profile}]: {c['requests']} requests "
                         f"({c['failures']} failed), {c['patterns']} patterns, "
                         f"{c['scans']} scans, {c['led']} led, {c['pauses']} pauses, "
                         f"{c['storm_aborts']} storm aborts, {c['no_start']} no-starts, "
                         f"{c['run_lost']} runs lost, {c['mdns']} mdns queries, "
                         f"{c['reboots']} reboots, {len(ALERTS)} alerts")
        return 1 if ALERTS else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--base", default="http://192.168.68.125")
    ap.add_argument("--profile", choices=sorted(PROFILES), default="household",
                    help="household = long qualification soak; torture = 15-min release gate")
    ap.add_argument("--hours", type=float, default=0, help="0 = run until stopped")
    ap.add_argument("--minutes", type=float, default=0, help="shorthand for sub-hour runs")
    ap.add_argument("--outdir", default=None)
    args = ap.parse_args()
    hours = args.hours or args.minutes / 60
    if args.profile == "torture" and not hours:
        hours = 10 / 60  # the release gate defaults to 10 minutes
    outdir = args.outdir or os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "logs",
        time.strftime(f"soak_{args.profile}_%Y%m%d_%H%M"))
    signal.signal(signal.SIGTERM, lambda *_: STOP.set())
    sys.exit(Soak(args.base, outdir, args.profile).run(hours))


if __name__ == "__main__":
    main()
