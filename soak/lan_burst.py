#!/usr/bin/env python3
"""Periodic unicast UDP bursts at a table: the MiniDune LAN-burst load.

Plain 1472 B datagrams to a closed port (9, discard) arrive faster than lwIP
drains them, and each one pins heap in a WiFi dynamic RX buffer until it does.
v0.2.4's cap of 8 buffers still costs ~24 KB per burst at 1000+ pps (DWG,
2026-11-17). The customer signature was a ~46 KB crater every 299.9 s, hence
the default period. Run it alongside realistic_soak.py (which only loads
HTTP) to stack a burst on top of the client load. A burst is skipped while
the table homes or does not answer.

    python3 soak/lan_burst.py --base http://<table-ip> --hours 10 \
        --log soak/logs/<run>/lan_burst.log

The flood shares 2.4 GHz airtime with every other table on the AP; keep the
rate modest (1000 pps = ~12 Mbit/s).
"""
import argparse
import datetime
import json
import os
import socket
import struct
import threading
import time
import urllib.parse
import urllib.request


def status(base):
    try:
        with urllib.request.urlopen(base + "/sand_status", timeout=5) as r:
            return json.loads(r.read())
    except Exception:
        return None


def app_burst(base, logdir):
    """The app's launch fan-out (realistic_soak.py's app session), concurrent.
    The /sand_log body is kept in logdir: the board's "Low memory:" lines."""
    def get(path):
        try:
            body = urllib.request.urlopen(base + path, timeout=30).read()
        except Exception:
            return
        if path == "/sand_log":
            with open(os.path.join(logdir, f"sandlog_burst_{time.strftime('%H%M%S')}.txt"), "wb") as f:
                f.write(body)
    ts = [threading.Thread(target=get, args=(p,), daemon=True)
          for p in ("/sand_status", "/sand_settings", "/sand_playlists", "/sand_patterns", "/sand_log")]
    for t in ts:
        t.start()
    for t in ts:
        t.join()


def _udp(host, size, port=9):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    payload = b"\0" * size
    return (lambda: sock.sendto(payload, (host, port))), sock.close


def _icmp(host, size):
    # macOS lets an unprivileged process send echo requests on a datagram socket
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_ICMP)
    body = b"\0" * size
    words = sum(struct.unpack(f"!{len(body) // 2}H", body)) + (8 << 8) + 0x4457
    words = (words >> 16) + (words & 0xFFFF)
    csum = ~(words + (words >> 16)) & 0xFFFF
    packet = struct.pack("!BBHHH", 8, 0, csum, 0x4457, 0) + body
    return (lambda: sock.sendto(packet, (host, 0))), sock.close


def _tcp(host, port):
    # a half-open connect, dropped at once: a port scanner / HTTP prober
    def send():
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.setblocking(False)
        sock.connect_ex((host, port))
        sock.close()
    return send, (lambda: None)


def _group(dest, payload, broadcast=False):
    # broadcast / multicast: reaches EVERY device on the LAN, other tables included
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if broadcast:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    else:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
    return (lambda: sock.sendto(payload, dest)), sock.close


# an mDNS question for a name nobody owns: costs a responder RX, never an answer
_MDNS_Q = (b"\0\0\0\0\0\x01\0\0\0\0\0\0" + b"\x0bdw-no-such-1\x05local\0" + b"\0\x01\0\x01")
_SSDP = b"M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: ssdp:all\r\n\r\n"

# kind: (default pps, sender factory).  The unicast kinds hit only the table;
# bcast/mdns/ssdp hit every device on the LAN (broadcast frames go out at the
# AP's basic rate, so keep their pps low).  The broadcast address is the
# table's /24.
KINDS = {
    "udp": (1000, lambda h: _udp(h, 1472)),       # the MiniDune repro
    "udp-small": (1000, lambda h: _udp(h, 64)),
    "icmp": (1000, lambda h: _icmp(h, 56)),       # ping flood
    "icmp-big": (500, lambda h: _icmp(h, 1400)),
    "tcp80": (100, lambda h: _tcp(h, 80)),        # connect storm on the web port
    "tcp-closed": (200, lambda h: _tcp(h, 81)),   # scan of a closed port
    "bcast": (200, lambda h: _group((h.rsplit(".", 1)[0] + ".255", 9), b"\0" * 512, broadcast=True)),
    "mdns": (200, lambda h: _group(("224.0.0.251", 5353), _MDNS_Q)),
    "ssdp": (200, lambda h: _group(("239.255.255.250", 1900), _SSDP)),
}


def burst(host, pps, secs, kind="udp"):
    """Send `pps` packets/s of `kind` for `secs` s; returns how many the OS accepted."""
    send, close = KINDS[kind][1](host)
    due = ok = 0
    t0 = time.monotonic()
    while (elapsed := time.monotonic() - t0) < secs:
        while due < int(elapsed * pps):
            due += 1
            try:
                send()
                ok += 1
            except OSError:  # ENOBUFS on the Mac side: drop it, keep the pace
                pass
        time.sleep(0.001)
    close()
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--base", required=True, help="e.g. http://192.168.68.156")
    ap.add_argument("--kind", choices=sorted(KINDS), default="udp")
    ap.add_argument("--pps", type=int, help="default depends on --kind")
    ap.add_argument("--secs", type=float, default=5)
    ap.add_argument("--every", type=float, default=300, help="seconds between bursts")
    ap.add_argument("--hours", type=float, default=12)
    ap.add_argument("--log", default="lan_burst.log")
    ap.add_argument("--app-burst", action="store_true",
                    help="fire the app's launch burst 1 s into every flood")
    a = ap.parse_args()
    host = urllib.parse.urlparse(a.base).hostname
    a.pps = a.pps or KINDS[a.kind][0]
    deadline = time.time() + a.hours * 3600

    def log(msg):
        line = f"{datetime.datetime.now():%Y-%m-%d %H:%M:%S} {msg}"
        print(line, flush=True)
        with open(a.log, "a") as f:
            f.write(line + "\n")

    def brief(st):
        if not st:
            return "unreachable"
        return (f"state={st.get('state')} heap={st.get('heap')} "
                f"min={st.get('heap_min')} largest={st.get('heap_largest')} "
                f"up={st.get('uptime')}")

    log(f"lan burst start: {host} {a.kind} {a.pps} pps x {a.secs}s every {a.every}s, {a.hours}h")
    while time.time() < deadline:
        before = status(a.base)
        state = (before or {}).get("state", "")
        if before is None or state.startswith("Home"):
            log(f"skip burst: {brief(before)}")
        else:
            # sample mid-burst: heap_min only records new lows, and 3 s after
            # the burst the board has already drained, so this is the burst's cost
            during = {}
            probe = threading.Timer(a.secs / 2, lambda: during.update(st=status(a.base)))
            probe.start()
            # --app-burst: land the phone app's launch burst inside the flood.
            # Its 5 concurrent requests alone dipped DWMP to 6776 free / 1524
            # largest (2026-11-28); by chance it meets a burst ~2% of sessions.
            app = threading.Timer(1.0, app_burst, (a.base, os.path.dirname(os.path.abspath(a.log)))) if a.app_burst else None
            if app:
                app.start()
            sent = burst(host, a.pps, a.secs, a.kind)
            probe.join()
            if app:
                app.join()
            time.sleep(3)  # let the board drain before sampling
            log(f"burst {a.kind} sent={sent} | before {brief(before)} | during {brief(during.get('st'))}"
                f" | after {brief(status(a.base))}")
        time.sleep(a.every)
    log("lan burst end")


if __name__ == "__main__":
    main()
