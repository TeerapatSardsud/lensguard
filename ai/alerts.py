"""Alert rules + Telegram sender (stdlib only). Rules (proposal section 1):
  rh_high      box RH >= RH_ALERT for 2 readings in a row
  door_open    lid open longer than door_after_s (0 = alert immediately; used to measure latency)
  node_silent  no record from a box / the gateway for SILENT_S  (+ a "back online" message)
  reboot       gateway restarted because of a crash/watchdog/brown-out (not power-on, not OTA)
  silica       gateway reports the fan ran a full cycle but RH barely dropped -> regenerate the gel
  sensor_stuck a box repeats exactly the same RH and temperature for STUCK_S -> DHT22 probably frozen/unplugged
Each alert type is rate-limited per box (COOLDOWN_S) so the phone is not spammed.
A failed Telegram call is retried in the background (RETRY_DELAYS_S) so the control loop never blocks.
"""
import json
import os
import threading
import time
import urllib.parse
import urllib.request

RH_ALERT = 60.0
SILENT_S = 180
STUCK_S = 30 * 60
COOLDOWN_S = 30 * 60
RETRY_DELAYS_S = (5, 15, 45)


class Telegram:
    def __init__(self, token=None, chat_id=None, dry_run=False):
        self.token = token or os.environ.get("TELEGRAM_BOT_TOKEN")
        self.chat_id = chat_id or os.environ.get("TELEGRAM_CHAT_ID")
        self.dry_run = dry_run or not (self.token and self.chat_id)
        if self.dry_run and not dry_run:
            print("[telegram] TELEGRAM_BOT_TOKEN / TELEGRAM_CHAT_ID not set -> alerts are only printed")

    def _post(self, text: str) -> bool:
        url = f"https://api.telegram.org/bot{self.token}/sendMessage"
        data = urllib.parse.urlencode({"chat_id": self.chat_id, "text": text}).encode()
        try:
            with urllib.request.urlopen(url, data=data, timeout=10) as r:
                return json.load(r).get("ok", False)
        except Exception as e:  # network down / API error: log and carry on, the control loop must not die
            print("[telegram] send failed:", e)
            return False

    def _retry(self, text: str, on_result=None):
        for i, delay in enumerate(RETRY_DELAYS_S, 1):
            time.sleep(delay)
            if self._post(text):
                print(f"[telegram] delivered on retry {i}")
                if on_result:
                    on_result(True, i)
                return
        print("[telegram] gave up after retries:", text.replace("\n", " | "))
        if on_result:
            on_result(False, None)

    def send(self, text: str, on_result=None) -> bool:
        """True = delivered on the first try. On failure the message is retried in a
        daemon thread; on_result(delivered, retry_attempt) then fires from that thread
        with the eventual outcome (never called when the first try succeeded)."""
        if self.dry_run:
            print("[telegram:dry]", text.replace("\n", " | "))
            return True
        if self._post(text):
            return True
        threading.Thread(target=self._retry, args=(text, on_result), daemon=True).start()
        return False


class AlertEngine:
    def __init__(self, sender, boxes=("box_A", "box_B"), door_after_s=120, log_path=None, on_sent=None):
        self.sender, self.boxes, self.door_after_s, self.log_path = sender, boxes, door_after_s, log_path
        self.on_sent = on_sent                    # e.g. Dashboard.on_alert(kind, box, text, sent_ms)
        self.last_sent = {}                       # (kind, box) -> wall time
        self.high_count = {b: 0 for b in boxes}
        self.door_since = {}                      # box -> (wall time opened, record ts)
        self.door_alerted = set()
        self.last_seen = {}                       # node -> wall time
        self.silent = set()
        self.same_since = {}                      # box -> ((rh, temp), wall time first seen)

    def _fire(self, kind, box, text, trigger_ts=None, force=False):
        now = time.time()
        if not force and now - self.last_sent.get((kind, box), 0) < COOLDOWN_S:
            return
        self.last_sent[(kind, box)] = now
        sent_ms = int(now * 1000)
        ok = self.sender.send(text, on_result=self._correction(kind, box, text, trigger_ts, sent_ms))
        if self.on_sent:
            self.on_sent(kind, box, text, sent_ms)
        if self.log_path:                         # used by tools/metrics.py for the alert-latency metric
            with open(self.log_path, "a") as f:
                f.write(json.dumps({"kind": kind, "box": box, "sent_ms": sent_ms,
                                    "trigger_ts": trigger_ts, "ok": ok, "text": text}, ensure_ascii=False) + "\n")

    def _correction(self, kind, box, text, trigger_ts, sent_ms):
        """Audit-log correction for a message delivered on a retry: the first record says
        ok:false (first attempt failed), so append the eventual outcome under the same
        sent_ms. tools/metrics.py measures only ok:true lines, so a delivered alert counts
        exactly once; a crash before the retry finishes leaves the ok:false line, as before."""
        if not self.log_path:
            return None
        log_path = self.log_path                  # narrowed local: closure can't re-narrow self.*

        def _cb(delivered, attempt):
            rec = {"kind": kind, "box": box, "sent_ms": sent_ms, "trigger_ts": trigger_ts,
                   "ok": delivered, "text": text, "corrects_ms": sent_ms}
            if delivered:
                rec["retry_attempt"] = attempt
            try:
                with open(log_path, "a") as f:
                    f.write(json.dumps(rec, ensure_ascii=False) + "\n")
            except OSError as e:
                print("[telegram] could not log retry outcome:", e)

        return _cb

    def on_record(self, r, rh_pred=None):
        nid, now = r.get("node_id"), time.time()
        self.last_seen[nid] = now
        if nid in self.silent:
            self.silent.discard(nid)
            self._fire("online", nid, f"✅ LensGuard: {nid} กลับมาส่งข้อมูลแล้ว", force=True)
        if nid == "gateway" and r.get("event") == "boot":
            why = r.get("detail", "?")
            if why == "ROLLBACK":
                self._fire("reboot", nid, "⏪ LensGuard: เฟิร์มแวร์ใหม่ของ gateway ค้างซ้ำหลายครั้ง "
                                          "ระบบถอยกลับไปใช้เฟิร์มแวร์เดิมแล้ว — แจ้งคนดูแล gateway", trigger_ts=r.get("ts"))
            elif why in ("PANIC", "TASK_WDT", "INT_WDT", "WDT", "BROWNOUT"):
                self._fire("reboot", nid, f"🔄 LensGuard: gateway รีสตาร์ทตัวเอง (สาเหตุ {why}) "
                                          "— ระบบกลับมาทำงานแล้ว ถ้าเกิดบ่อยแจ้งคนดูแล gateway", trigger_ts=r.get("ts"))
            return
        if nid == "gateway" and r.get("event") == "silica":
            b, drop = r.get("box", "?"), float(r.get("value", 0))
            change = f"ลดลงแค่ {drop:.1f}%" if drop >= 0 else f"กลับเพิ่มขึ้น {-drop:.1f}%"
            self._fire("silica", b, f"🧂 LensGuard: {b} พัดลมทำงานครบ 30 นาทีแล้ว แต่ความชื้น{change} "
                                    "— ซิลิกาเจลน่าจะอิ่มตัว กรุณาเปลี่ยนหรืออบใหม่", trigger_ts=r.get("ts"))
            return
        if nid not in self.boxes:
            return
        if r.get("valid", 1) and r.get("rh") is not None:
            rh = float(r["rh"])
            self.high_count[nid] = self.high_count[nid] + 1 if rh >= RH_ALERT else 0
            if self.high_count[nid] >= 2:
                msg = f"⚠️ LensGuard: {nid} ความชื้น {rh:.0f}% (เกิน {RH_ALERT:.0f}%)"
                if rh_pred is not None:
                    msg += f"\nAI คาดว่าอีก 10 นาที ≈ {rh_pred:.0f}%"
                self._fire("rh_high", nid, msg + "\nพัดลมกำลังทำงาน / กรุณาตรวจสอบกล่อง", trigger_ts=r.get("ts"))
            # frozen sensor: a live DHT22 flickers by 0.1 now and then; identical RH+temp for 30 min is suspicious
            key = (round(rh, 1), round(float(r.get("temp", 0)), 1))
            prev, since = self.same_since.get(nid, (None, now))
            if key != prev:
                self.same_since[nid] = (key, now)
            elif now - since >= STUCK_S:
                self._fire("sensor_stuck", nid, f"🧊 LensGuard: {nid} อ่านได้ค่าเดิมเป๊ะ (RH {key[0]}% / {key[1]}°C) "
                                                f"มา {int((now - since) / 60)} นาที — เซ็นเซอร์ DHT22 อาจค้างหรือหลุด "
                                                "กรุณาตรวจสาย", trigger_ts=r.get("ts"))
        if r.get("door"):
            self.door_since.setdefault(nid, (now, r.get("ts")))
        else:
            self.door_since.pop(nid, None)
            self.door_alerted.discard(nid)
        self.tick()

    def tick(self):
        now = time.time()
        for b, (since, ts) in list(self.door_since.items()):
            if b not in self.door_alerted and now - since >= self.door_after_s:
                self.door_alerted.add(b)
                mins = (now - since) / 60
                self._fire("door_open", b, f"🚪 LensGuard: ฝา {b} เปิดค้างไว้"
                                           + (f" {mins:.0f} นาที" if mins >= 1 else "") + " — กรุณาปิดให้สนิท",
                           trigger_ts=ts, force=self.door_after_s == 0)
        for nid in list(self.boxes) + ["gateway"]:
            seen = self.last_seen.get(nid)
            if seen and nid not in self.silent and now - seen > SILENT_S:
                self.silent.add(nid)
                self._fire("silent", nid, f"📡 LensGuard: ไม่ได้รับข้อมูลจาก {nid} มา {int(now - seen)} วินาที "
                                          "— ตรวจสอบไฟ/Wi-Fi/บอร์ด", force=True)
