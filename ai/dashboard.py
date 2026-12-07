"""Web dashboard served by ai/service.py (no extra process, no credentials in the browser).

    python ai/service.py                    -> open http://localhost:8080  (on the Pi: http://<pi-ip>:8080)

The service already receives every record from NETPIE, so it keeps the latest state + 1-minute RH history
per box here and serves:
    GET /              ai/web/index.html
    GET /api/state     JSON snapshot (?range=60|360|1440 minutes)
Read-only, standard library only. NETPIE (shadow + feed) stays the cloud storage (M5); this page is the
dashboard/UX layer.
"""
import json
import os
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

from alerts import RH_ALERT
from controller import OFF_THRESHOLD, ON_THRESHOLD

WEB_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web")
KEEP_MIN = 48 * 60          # history kept in memory (minutes)
ONLINE_S = 120              # a node is "online" if it sent something within this many seconds
STALE_BANNER_S = int(os.environ.get("LENSGUARD_STALE_BANNER_S", "300"))  # no record for this long -> auto banner (manual --banner wins)


class Dashboard:
    # A device stamp further ahead of our receive time than this is physically impossible for a
    # live delivery (it means the device clock is fast); fall back to rx_ms. Kept above the AI
    # horizon so a legitimately-forecast timestamp is never clamped.
    MAX_TS_SKEW_MS = 10 * 60_000
    def __init__(self, boxes=("box_A", "box_B"), banner="", model_name=None):
        self.boxes, self.banner, self.model_name = boxes, banner, model_name
        self.lock = threading.Lock()
        self.latest = {}                                   # node -> last record (incl. rx_ms)
        self.fan = {b: 0 for b in boxes}
        self.door_since = {}                               # box -> data time the lid opened
        self.hist = {b: {} for b in boxes}                 # box -> {minute: [rh, temp, fan, door]}
        self.pred = {}                                     # box -> {"pred", "fan_cmd", "t"}
        self.alerts = deque(maxlen=30)
        self.events = deque(maxlen=30)                     # gateway events (fan / silica / boot)
        self.data_now = 0                                  # newest data timestamp seen (ms)
        self.last_rx_ms = 0                                # newest Pi receive time (ms) - clock-trustworthy freshness
        self.started = int(time.time() * 1000)

    # ---------------------------------------------------------------- input
    def ingest(self, r):
        t = r.get("ts") or r.get("rx_ms") or int(time.time() * 1000)
        # A record whose device stamp is far ahead of our own receive time is on a drifted
        # clock (seen: gateway crystal free-running ~15x). Preloaded history never passes
        # through DriftCorrector, so trust rx_ms here: otherwise data_now jumps into the
        # future, the chart plots on a phantom timeline, and the AI warmup window - which is
        # relative to data_now - can never fill with real, correctly-timed rows.
        rx = r.get("rx_ms")
        if rx and t - rx > self.MAX_TS_SKEW_MS:
            t = rx
        nid = r.get("node_id")
        with self.lock:
            self.data_now = max(self.data_now, t)
            self.last_rx_ms = max(self.last_rx_ms, r.get("rx_ms") or 0)
            if nid == "gateway":
                if r.get("event"):
                    self.events.appendleft(r)
                    if r["event"] == "fan" and r.get("box") in self.fan:
                        self.fan[r["box"]] = int(float(r.get("value", 0)))
                    return
                for b in self.boxes:
                    # fan_box_A (repo/simulator convention) or box_A_fan (gateway-latest heartbeat)
                    for key in (f"fan_{b}", f"{b}_fan"):
                        if key in r:
                            self.fan[b] = int(r[key])
                self.latest[nid] = r
                return
            if nid not in self.hist:
                self.latest[nid] = r                       # unknown/simulated extra node: shown in status only
                return
            prev = self.latest.get(nid, {})
            self.latest[nid] = r if r.get("valid", 1) else {**prev, **{k: r[k] for k in ("door", "rx_ms", "ts", "valid")
                                                                       if k in r}}
            if r.get("door"):
                self.door_since.setdefault(nid, t)
            else:
                self.door_since.pop(nid, None)
            if r.get("valid", 1) and r.get("rh") is not None:
                m = t // 60_000
                self.hist[nid][m] = [float(r["rh"]), r.get("temp"), self.fan[nid], int(r.get("door", 0))]
                if len(self.hist[nid]) > KEEP_MIN + 60:
                    cutoff = m - KEEP_MIN
                    self.hist[nid] = {k: v for k, v in self.hist[nid].items() if k >= cutoff}

    def on_pred(self, box, pred, fan_cmd, t):
        with self.lock:
            self.pred[box] = {"pred": round(pred, 1), "fan_cmd": int(fan_cmd), "t": t}

    def forget_all(self):
        """Drop per-node chart history + model badges + the event queue: used when the clock
        corrector rebases timestamps, so old (uncorrected) minutes never mix with corrected ones
        on the chart. Events must be dropped too: their rows carry the raw device ts until the
        first corrected ingest, and the UI prints that ts — an un-cleared queue shows entries
        days in the future after a rebase."""
        with self.lock:
            self.hist = {b: {} for b in self.boxes}
            self.pred = {}
            self.data_now = 0
            self.events.clear()

    def on_alert(self, kind, box, text, sent_ms):
        with self.lock:
            self.alerts.appendleft({"kind": kind, "box": box, "text": text, "sent_ms": sent_ms})

    def preload(self, path, hours=24):
        """Fill the charts from the service's own log after a restart."""
        if not os.path.exists(path):
            return 0
        since = int(time.time() * 1000) - hours * 3_600_000
        n = 0
        with open(path) as f:
            for line in f:
                try:
                    r = json.loads(line)
                except ValueError:
                    continue
                if (r.get("rx_ms") or 0) >= since:
                    self.ingest(r); n += 1
        return n

    # ---------------------------------------------------------------- output
    def _banner_spec(self, now):
        """Manual --banner wins; otherwise auto-warn when records stopped arriving (Pi clock,
        so a gateway clock skew can never hide an outage). Returns (i18n_key, args, literal_text)
        — the client renders `key` in TH/EN; only a manual --banner is literal text."""
        if self.banner:
            return "", {}, self.banner
        if not self.last_rx_ms:
            return "", {}, ""                            # never received anything: header already says so
        stale_s = (now - self.last_rx_ms) / 1000
        if stale_s < STALE_BANNER_S:
            return "", {}, ""
        last_local = time.strftime("%d/%m %H:%M", time.localtime(self.last_rx_ms / 1000))
        # mirror the page's Math.round (floor(x+0.5)), and round rather than floor: the cards phrase the
        # same age with ago(), so flooring here printed "no new data for 14 minutes" beside
        # "last known 15 min ago" for the same record
        return "stale", {"mins": int(stale_s / 60 + 0.5), "last": last_local}, ""

    def snapshot(self, range_min=360):
        now = int(time.time() * 1000)
        with self.lock:
            lo = self.data_now // 60_000 - range_min
            boxes = {}
            for b in self.boxes:
                r = self.latest.get(b, {})
                rx = r.get("rx_ms")
                boxes[b] = {
                    "rh": r.get("rh"), "temp": r.get("temp"), "door": r.get("door"), "valid": r.get("valid", 1),
                    "fan": self.fan[b], "last_rx_ms": rx, "online": bool(rx and now - rx < ONLINE_S * 1000),
                    "door_since": self.door_since.get(b), "pred": self.pred.get(b),
                    "series": [[m * 60_000, v[0], v[2]] for m, v in sorted(self.hist[b].items()) if m >= lo],
                }
            gw = dict(self.latest.get("gateway", {}))
            grx = gw.get("rx_ms")
            gw["online"] = bool(grx and now - grx < ONLINE_S * 1000)
            extra = sorted(n for n in self.latest if n not in self.boxes and n != "gateway")
            bkey, bargs, btext = self._banner_spec(now)
            return {
                "server_now_ms": now, "data_now_ms": self.data_now, "range_min": range_min,
                "banner": btext, "banner_key": bkey, "banner_args": bargs,
                "model": self.model_name, "last_rx_ms": self.last_rx_ms,
                "thresholds": {"fan_on": ON_THRESHOLD, "fan_off": OFF_THRESHOLD, "alert": RH_ALERT},
                "boxes": boxes, "gateway": gw, "extra_nodes": extra,
                "alerts": list(self.alerts)[:15], "events": list(self.events)[:15],
            }

    # ---------------------------------------------------------------- HTTP
    def serve(self, host="0.0.0.0", port=8080):
        dash = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *a):            # keep the service log clean
                pass

            def _send(self, code, body, ctype):
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                u = urlparse(self.path)
                if u.path in ("/", "/index.html"):
                    with open(os.path.join(WEB_DIR, "index.html"), "rb") as f:
                        return self._send(200, f.read(), "text/html; charset=utf-8")
                if u.path == "/api/state":
                    try:
                        rng = int(parse_qs(u.query).get("range", ["360"])[0])
                    except ValueError:
                        rng = 360
                    rng = max(10, min(rng, KEEP_MIN))
                    return self._send(200, json.dumps(dash.snapshot(rng)).encode(), "application/json")
                self._send(404, b"not found", "text/plain")

        httpd = ThreadingHTTPServer((host, port), Handler)
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        return httpd


if __name__ == "__main__":
    # self-check: python ai/dashboard.py  (CI: "Dashboard timeline sanity unit test")
    RX = 1_795_160_000_000
    a = Dashboard(); a.ingest({"node_id": "box_A", "rx_ms": RX, "ts": RX + 12 * 3600_000, "rh": 50, "valid": 1})
    assert a.data_now == RX, "drifted device ts must fall back to rx_ms"
    b = Dashboard(); b.ingest({"node_id": "box_A", "rx_ms": RX, "ts": RX + 60_000, "rh": 50, "valid": 1})
    assert b.data_now == RX + 60_000, "normal skew must keep the device ts"
    c = Dashboard(); c.ingest({"node_id": "box_A", "rx_ms": RX, "ts": RX - 30_000, "rh": 50, "valid": 1})
    assert c.data_now == RX - 30_000, "a device clock slightly behind must not be clamped"
    d = Dashboard()
    d.ingest({"node_id": "gateway", "event": "fan", "box": "box_A", "value": 1, "ts": RX, "rx_ms": RX})
    assert len(d.events) == 1
    d.forget_all()
    assert not d.events, "clock rebase must drop raw-timestamped events too"
    print("dashboard self-check OK")
