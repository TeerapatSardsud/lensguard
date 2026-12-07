# Dashboard usage guide (for the photo club / first-time user)

The LensGuard web dashboard is one HTML file (`ai/web/index.html`) served by the AI service
(`ai/dashboard.py`) on **port 8080** of whatever machine runs `ai/service.py` — today a Raspberry Pi 4.
Open `http://<pi-ip>:8080` on the same Wi-Fi. Nothing needs to be installed on the phone.

This guide is written for the person using the cabinet, not for the developer. It covers what each
area means, what to do when an alert fires, and the small set of controls.

## What you are looking at

The page has three stacked areas, in the order you should read them:

1. **ภาพรวม (Overview)** — one card per box plus a gateway card. This is the "right now" view.
2. **ความชื้นสัมพัทธ์ (Relative humidity)** — the history chart, with the AI forecast and the fan bands.
3. **การแจ้งเตือน / เหตุการณ์ (Alerts / Events)** — what the system already told you, and why the fan moved.

A colour dot in the top-right corner tells you whether the page is receiving data at all. If it says
**รอข้อมูลจากเกตเวย์** (waiting for the gateway) the numbers below are frozen at their last values, not live.

## Reading a box card

| Field | Meaning |
|---|---|
| อุณหภูมิ (temperature) | DHT22 inside that box, °C |
| ฝากล่อง (lid) | เปิด = lid open, ปิด = lid closed (reed switch) |
| พัดลม (fan) | เปิด/ปิด plus the **_reason_** it is in that state — see below |
| RH % + a sentence | The reading plus a verdict: อยู่ในเกณฑ์ดี / เริ่มสูง ควรเฝ้าดู / ถึงเกณฑ์เปิดพัดลม / ชื้นเกิน เสี่ยงเชื้อรา |
| AI คาดการณ์อีก 10 นาที | The forecast for 10 minutes from now. While the model is warming up (first ~16 min after a restart) it says so instead of a number — that is expected, not a fault. |

The target band is **45–55 %RH**. Below 45 is fine (some sources recommend 40–50 for lens storage); above
55 the fan runs; a sustained 70+ for days is where fungus actually grows.

## Why the fan says what it says

The reason label is the single most useful field on the page — it distinguishes the AI doing its job from
the gateway's own backup rule:

| Label | Who decided | What it means |
|---|---|---|
| คำสั่งจาก AI | the Python service | A forecast crossed the threshold; normal operation |
| กฎสำรองของเกตเวย์ | the ESP32 gateway | The AI has not sent a command for 2 min, so the gateway used its own ≥55 %/≤45 % rule. Still safe, but the AI is not in the loop — check the AI service. |
| ครบ 30 นาที พัดลมหยุดพัก | gateway safety timeout | The fan hit its 30-minute cap and is resting. If this repeats every cycle, the silica gel is probably saturated — see below. |
| ไม่มีข้อมูลจากกล่อง | gateway safety | No fresh RH for over 60 s, so the fan was forced off rather than run blind |
| กำลังอัปเดตเฟิร์มแวร์ | OTA | Fans are held off while new firmware is written |
| สั่งจากปุ่ม/สวิตช์ | a person | Someone pressed the BOOT button on the gateway; auto control pauses for 10 min |
| บูตเกตเวย์ | gateway boot | Not a decision — just the state the fan was already in when the gateway started |

**If you see กฎสำรองของเกตเวย์ for more than a few minutes**, the AI service or the network to it is down.
The cabinet is still protected by the gateway rule, so nothing is urgent, but the forecast and the
Telegram alerting are not working.

## Reading the gateway card

Below the two box cards is a summary card for the ESP32 gateway itself:

- **Wi-Fi** — signal quality and dBm. **ดีมาก/ดี/พอใช้/อ่อน** is qualitative; dBm is the real number
  (closer to 0 is better, −70 is weak).
- **เวลาทำงานต่อเนื่อง (uptime)** — how long since the gateway last restarted. A number that keeps
  resetting to minutes means the board is rebooting: check power.
- **ข้อมูลรอส่ง (buffered)** — records held in the gateway's 120-entry ring buffer because the internet
  was down. It drains by itself when the link returns. If it sits at 120 and does not move, the link is
  still down and oldest records are being overwritten.
- **แพ็กเก็ตที่รับ (ซ้ำ)** — `received (duplicates)`. A duplicate count that grows fast against a flat
  received count means ACKs are being lost between node and gateway.
- **โมเดล AI** — the model name, or ไม่มีโมเดล ใช้กฎสำรอง when the AI service is not publishing.

When the gateway is **offline**, the card relabels its rows (**เวลาทำงานตอนติดต่อได้** = uptime at last
contact) and adds one plain sentence saying when those values were received. An offline card with a good
Wi-Fi number is not a contradiction — the signal reading is also from that last contact.

## The controls

| Control | What it does |
|---|---|
| **1 ชม. / 6 ชม. / 24 ชม.** | Chart window. The choice is remembered in the browser. At 6 h and 24 h the line is a per-bucket average with a faint min–max band behind it, because 1-minute points would be less than a pixel apart. |
| **ตารางข้อมูล** | Shows the same data as a table, newest first. Useful when you need an exact value or a timestamp. |
| **TH / EN** | Switches every string on the page. The choice persists. Telegram messages are **not** retranslated — they stay in the language they were sent in. |
| **Theme** | Cycles อัตโนมัติ → สว่าง → มืด. อัตโนมัติ follows the phone's dark mode. |

Hover (or, on a phone, drag along) the chart to get a tooltip: it shows both boxes at that instant, the
forecast if one exists, and the fan state. Use ← / → when the chart has keyboard focus.

## What to do when an alert arrives

Alerts also go to the Telegram group. The dashboard's **การแจ้งเตือน** panel keeps the recent ones.

The thresholds are worth knowing because they are **not** the same numbers as the fan rule: the Telegram
alert fires at **RH ≥ 60 %** for two consecutive readings, while the fan starts at **55 %**. A box sitting
at 56–59 % will run its fan without ever alerting — that is by design, not a bug.

| Alert | First thing to check | Usual cause |
|---|---|---|
| ⚠️ ความชื้น … (เกิน 60%) — RH ≥ 60 % twice in a row | The chart for the last 6 h, and the fan reason | Silica gel saturated, or the box seal leaking. If the fan has been running and RH did not fall, it is the gel. |
| 🚪 ฝา … เปิดค้างไว้ (lid open > 2 min) | Is the lid actually shut? | Box not closed properly, or the magnet slipped out of position. The reed reads "closed" via a magnet, so a lid that looks shut but has lost its magnet reads open. |
| 📡 ไม่ได้รับข้อมูลจาก … — no data for 180 s | The gateway card's last-contact time and its uptime | Node power, node out of ESP-NOW range, or the gateway rebooted. If both boxes go silent together it is the gateway or the network, not a node. |
| ✅ … กลับมาส่งข้อมูลแล้ว (box back) | — | Informational; no action. |
| Gateway restarted (crash/watchdog) | The gateway uptime row, and whether the fan reason reads บูตเกตเวย์ | Power supply sagging, or a firmware watchdog reset. Not the same as a planned reboot. |
| Sensor stuck (same RH **and** temperature for 30 min) | The box card | DHT22 frozen or a loose wire. A genuinely stable box still moves by 0.1 °C; an identical pair of values for half an hour is the signature. |

Every alert type is rate-limited per box (a 30-minute cooldown) so the phone is not spammed, and a failed
Telegram send is retried in the background.

> [!IMPORTANT]
> **The silica-gel alert does not fire in the field today.** `ai/alerts.py` implements a `silica` rule, but it
> depends on the gateway reporting a fan cycle that failed to lower RH, and the firmware running on the board
> no longer emits that event. There are zero `silica` events in the real log. Judge the gel yourself from the
> chart: if a 30-minute fan run barely moves RH, regenerate it (oven 100–120 °C for 2–3 h, or fresh
> indicator silica).

**The one number to trust for "is this live?" is the last-contact time, not the sensor value.** A stale
but plausible RH looks identical to a live one on a card; only the age distinguishes them.

## Known limitations worth telling users

- The AI forecast is currently trained on synthetic data, so treat **AI คาดการณ์อีก 10 นาที** as indicative,
  not authoritative. The 55/45 gateway rule is the dependable part.
- There is **no ambient (room) humidity sensor**. The cabinet's own RH is all that is measured, so the
  dashboard cannot tell you whether the room got more humid or the gel stopped working — only that the
  box did.
- The two DS18B20 probes are **cabinet reference** thermometers, not outside temperature. That is why the
  "outside temperature" row shows อุณหภูมิอ้างอิงตู้ A/B instead.
- The LDR reads **room light at the gateway**, not inside the box, so it cannot detect a lid being opened.
  The reed switch is the door sensor.
