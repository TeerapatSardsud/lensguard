
#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <esp_now.h>
#include <time.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "secrets.h"

#define NETPIE_HOST "mqtt.netpie.io"
#define USE_TLS                    // ลบบรรทัดนี้เพื่อกลับไป 1883 แบบเดิม
#ifdef USE_TLS
#define NETPIE_PORT 8883
#else
#define NETPIE_PORT 1883
#endif
#define TOPIC_DATA "@msg/lensguard/data"
#define TOPIC_FAN  "@msg/lensguard/fan"
#define TOPIC_FAN_A "@msg/lensguard/fanA"
#define TOPIC_FAN_B "@msg/lensguard/fanB"
#define FAN_PIN_A 26                 // KY-019 #1 
#define FAN_PIN_B 27                 // KY-019 #2 
// Fan safety envelope (M7). Keep these values in sync with common/protocol.h:
//   FAN_MAX_ON_MS there is (30UL * 60 * 1000) — the same 30-minute cap the report
//   and docs/test_plan.md quote. This build redefined it as 5 minutes, so the fan
//   stopped and rested far more often than the safety rule we documented, and a
//   run that should have proven "30 min on, 5 min rest" never did.
#define FAN_MAX_ON_MS 1800000UL      // timeout ปิดเอง 30 นาที (M7) — ตรงกับ common/protocol.h
#define FAN_REST_MS    300000UL      // ปิดแล้วพัก 5 นาทีก่อนอนุญาตให้เปิดใหม่ (M7)
#define AUTO_FAN                     // ลบบรรทัดนี้ถ้าไม่ต้องการให้ gateway ตัดสินใจเอง
#define RH_ON_PCT        55.0f       // RH >= ค่านี้ -> เปิดพัดลม
#define RH_OFF_PCT       45.0f       // RH <= ค่านี้ -> ปิดพัดลม
#define RH_STALE_MS      60000UL     // ไม่ได้ค่า RH ใหม่นานกว่านี้ = ข้อมูลเก่า
#define AUTO_RESTART_MS  60000UL     // หลังปิดพัดลม รอก่อนอนุญาตให้เปิดใหม่
#define MANUAL_HOLD_MS   600000UL    // หลังสั่งมือ หยุด auto 10 นาที
#define AI_ALIVE_MS      120000UL    // AI สั่งมาภายในเวลานี้ = AI คุมอยู่
#define DS_A_PIN    25     // DS18B20 ตู้ A
#define DS_B_PIN    4      // DS18B20 ตู้ B
#define LDR_A_PIN   32    // LDR ตู้ A 
#define LDR_B_PIN   34     // LDR ตู้ B
#define MQ135_PIN   35 
#define TEST_BOOT_BUTTON   // ลบบรรทัดนี้เมื่อทดสอบเสร็จ
#define BTN_PIN 0          // ปุ่ม BOOT บนบอร์ด กดแล้วเป็น LOW

#define FW_VERSION "1.2"

struct AckMsg { uint32_t seq; };
struct RxItem { uint8_t mac[6]; char data[200]; };

static QueueHandle_t rxQueue;
#ifdef USE_TLS
static WiFiClientSecure net;
#else
static WiFiClient net;
#endif
static PubSubClient mqtt(net);
static uint32_t lastSeq[2] = {0, 0};
static const char *NODE_IDS[2] = {"box_A", "box_B"};
static bool fanCmd[2] = {false, false};   // last AI decision (logged + echoed to shadow)
static const int FAN_PINS[2] = {FAN_PIN_A, FAN_PIN_B};
static uint32_t fanOnAt[2] = {0, 0};
static bool fanDirty = true;    // true = ต้องส่งสถานะพัดลมขึ้น shadow (เริ่มเป็น true เพื่อล้างค่าเก่าตอนบูต)
static int lastFanReported[2] = {-1, -1};  // สถานะพัดลมล่าสุดที่ส่งขึ้น @msg แล้ว (-1 = ยังไม่เคยส่ง)
static float    lastRh[2]      = {NAN, NAN};
static uint32_t lastRhAt[2]    = {0, 0};
static uint32_t manualUntil[2] = {0, 0};   // เวลาที่โหมดมือสิ้นสุด (0 = ไม่ได้อยู่ในโหมดมือ)
static uint32_t lastAiAt[2]    = {0, 0};
static uint32_t fanOffAt[2]    = {0, 0};
static uint32_t fanRestUntil[2] = {0, 0};   // M7: ห้ามเปิดซ้ำก่อนเวลานี้ (หลัง timeout)
static uint32_t rxOk = 0, rxDup = 0;              // ตัวนับแพ็กเก็ตจากโหนด (ส่งขึ้น @msg heartbeat)
static int fanState(int i) { return digitalRead(FAN_PINS[i]) == HIGH ? 1 : 0; }   // สถานะจริงที่ขา GPIO
static OneWire owA(DS_A_PIN), owB(DS_B_PIN);
static DallasTemperature dsA(&owA), dsB(&owB);

static int readAdcAvg(int pin) {          // เฉลี่ย 8 ครั้ง ลดสัญญาณรบกวน
  long s = 0;
  for (int i = 0; i < 8; i++) { s += analogRead(pin); delay(1); }
  return (int)(s / 8);
}

static const char *lastFanWhy[2] = {"boot", "boot"};   // เหตุผลล่าสุดที่พัดลมเปลี่ยนสถานะ (ส่งเป็น detail ใน fan event)
static void driveFan(int i, bool on, const char *why) {
  fanCmd[i] = on;
  lastFanWhy[i] = why;
   if (on  && !fanState(i)) fanOnAt[i]  = millis();   // เปิดซ้ำไม่รีเซ็ตเวลา timeout
   if (!on &&  fanState(i)) fanOffAt[i] = millis();
  digitalWrite(FAN_PINS[i], on ? HIGH : LOW);   // KY-019 เป็น active-high
  fanDirty = true;
}
#ifdef TEST_BOOT_BUTTON
static void bootButtonTest() {
  static bool wasDown = false, longDone = false;
  static uint32_t downAt = 0;
  bool down = (digitalRead(BTN_PIN) == LOW);
  uint32_t now = millis();
  if (down && !wasDown) { downAt = now; longDone = false; }
  if (down && !longDone && now - downAt >= 1000) {            // กดค้าง: สลับพัดลม B
    driveFan(1, !fanState(1), "manual");
     manualUntil[1] = millis() + MANUAL_HOLD_MS;
    Serial.printf("[btn] fan B -> %s\n", fanState(1) ? "ON" : "OFF");
    longDone = true;
  }
  if (!down && wasDown && !longDone && now - downAt >= 30) {  // กดสั้น: สลับพัดลม A
    driveFan(0, !fanState(0), "manual");
    manualUntil[0] = millis() + MANUAL_HOLD_MS;
    Serial.printf("[btn] fan A -> %s\n", fanState(0) ? "ON" : "OFF");
  }
  wasDown = down;
}
#endif
// millis()-based fallback when SNTP hasn't run yet -> DriftCorrector on the Pi
// rebases anyway, and a 1970 stamp would be worse than none.
static uint64_t nowMs() {
  time_t t = time(nullptr);
  return (t > 1600000000) ? (uint64_t)t * 1000ULL : (uint64_t)(millis() / 1000) * 1000ULL;
}

static int parseOnOff(const char *s) {
  if (!strcasecmp(s, "1") || !strcasecmp(s, "on")  || !strcasecmp(s, "true"))  return 1;
  if (!strcasecmp(s, "0") || !strcasecmp(s, "off") || !strcasecmp(s, "false")) return 0;
  return -1;
}

static void onFanCommand(char *topic, uint8_t *payload, unsigned len) {
  if (strcmp(topic, TOPIC_DATA) == 0) return;
  Serial.printf("[mqtt] topic=%s len=%u\n", topic, len);
  // สวิตช์จาก dashboard: topic /fanA หรือ /fanB payload สั้นๆ เช่น 1/0
  int idx = strstr(topic, "/fanA") ? 0 : strstr(topic, "/fanB") ? 1 : -1;
  if (idx >= 0) {
    char b[24];
    size_t n = len < sizeof(b) - 1 ? len : sizeof(b) - 1;
    memcpy(b, payload, n); b[n] = 0;
    Serial.printf("[mqtt] %s <= %s\n", topic, b);
    int v = parseOnOff(b);
    if (v >= 0) {
      driveFan(idx, v != 0, "manual");
      manualUntil[idx] = millis() + MANUAL_HOLD_MS;
      Serial.printf("[fan] %s <= dashboard %s\n", NODE_IDS[idx], v ? "ON" : "OFF");
    }
    return;
  }
  StaticJsonDocument<256> d;
  if (deserializeJson(d, payload, len)) { Serial.println("[fan] bad json"); return; }
  const char *id = d["node_id"] | "";
  int v = d["fan"] | -1;
  for (int i = 0; i < 2; i++)
    if (strcmp(id, NODE_IDS[i]) == 0 && v >= 0) {
        driveFan(i, v != 0, "ai");
        lastAiAt[i] = millis();
      const char *pred = (const char *)(d["pred"] | "?");
      Serial.printf("[fan] %s <= AI cmd %s (pred=%s)\n", id, fanCmd[i] ? "ON" : "OFF", pred);
     
    }
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onEspNowRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  const uint8_t *mac = info->src_addr;
#else
void onEspNowRecv(const uint8_t *mac, const uint8_t *data, int len) {
#endif
  if (len <= 0 || len >= (int)sizeof(RxItem::data)) return;
  RxItem it;
  memcpy(it.mac, mac, 6);
  memcpy(it.data, data, len);
  it.data[len] = 0;
  xQueueSend(rxQueue, &it, 0);
}

static void ensureWifi() {
  static bool wasUp = false;
  static uint32_t lastTry = 0;
  if (WiFi.status() == WL_CONNECTED) {
    if (!wasUp) {
      wasUp = true;
      Serial.printf("Wi-Fi OK, IP %s, channel %d  <-- set ESPNOW_CHANNEL on the nodes to this\n",
                    WiFi.localIP().toString().c_str(), WiFi.channel());
      configTime(7 * 3600, 0, "pool.ntp.org", "time.google.com");
    }
    return;
  }
  wasUp = false;
  if (lastTry && millis() - lastTry < 20000) return;    // ลองใหม่ทุก 20 วินาที ไม่บล็อก loop
  lastTry = millis();
  Serial.printf("Connecting Wi-Fi '%s' ...\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

static void ensureMqtt() {
  if (mqtt.connected() || WiFi.status() != WL_CONNECTED) return;
  static uint32_t last = 0;
  if (last != 0 && millis() - last < 5000) return;
  last = millis() ? millis() : 1;
  Serial.print("Connecting NETPIE ...");
  if (mqtt.connect(NETPIE_CLIENT_ID, NETPIE_TOKEN, NETPIE_SECRET)) {
    Serial.println(" connected");
    mqtt.subscribe(TOPIC_FAN);
    mqtt.subscribe(TOPIC_FAN_A);
    mqtt.subscribe(TOPIC_FAN_B);
    mqtt.subscribe("@msg/#");
  } else {
    Serial.printf(" failed, rc=%d\n", mqtt.state());
  }
}

static void publishShadow(const JsonDocument &doc) {
  char buf[300];
  serializeJson(doc, buf, sizeof(buf));
  bool ok = mqtt.connected() && mqtt.publish("@shadow/data/update", buf);
  Serial.printf("[NETPIE %s] %s\n", ok ? "ok" : "FAILED", buf);
}

struct Rec { uint8_t idx; uint8_t door; uint8_t flags; uint32_t seq; float temp; float rh; uint64_t ts; };
#define BUF_N 120
static Rec recBuf[BUF_N];
static uint16_t bufHead = 0, bufCount = 0;

static bool publishRec(const Rec &r) {
  if (!mqtt.connected()) return false;
  const char *id = NODE_IDS[r.idx];
  StaticJsonDocument<384> out;
  JsonObject d = out.createNestedObject("data");
  String prefix = String(id) + "_";
  if (r.flags & 1) d[prefix + "temp"] = r.temp;
  if (r.flags & 2) d[prefix + "rh"] = r.rh;
  d[prefix + "door"] = r.door;
  d[prefix + "seq"] = r.seq;
  char sbuf[300];
  size_t sn = serializeJson(out, sbuf, sizeof(sbuf));
  bool ok1 = mqtt.publish("@shadow/data/update", (const uint8_t *)sbuf, sn);

  StaticJsonDocument<384> rec;
  rec["node_id"] = id;
  rec["seq"] = r.seq;
  rec["ts"] = r.ts;
  if (r.flags & 1) rec["temp"] = r.temp;
  if (r.flags & 2) rec["rh"] = r.rh;
  rec["door"] = r.door;
  rec["valid"] = (r.flags & 4) ? 1 : 0;
  char rbuf[256];
  size_t rn = serializeJson(rec, rbuf, sizeof(rbuf));
  bool ok2 = mqtt.publish(TOPIC_DATA, (const uint8_t *)rbuf, rn);
  Serial.printf("[NETPIE %s] %s\n", ok1 ? "ok" : "FAILED", sbuf);
  Serial.printf("[NETPIE @msg %s] %s\n", ok2 ? "ok" : "FAILED", rbuf);
  return ok1 && ok2;
}

static void sendRec(const Rec &r) {
  if (bufCount == 0 && publishRec(r)) return;      // ปกติส่งตรง ถ้ามีของค้างต้องต่อคิวเพื่อรักษาลำดับ
  if (bufCount == BUF_N) { bufHead = (bufHead + 1) % BUF_N; bufCount--; Serial.println("[buf] full, dropped oldest"); }
  recBuf[(bufHead + bufCount) % BUF_N] = r;
  bufCount++;
  Serial.printf("[buf] queued, %u waiting\n", bufCount);
}

static void flushBuffer() {
  for (int k = 0; k < 4 && bufCount > 0 && mqtt.connected(); k++) {   // ครั้งละไม่เกิน 4 รายการ ไม่บล็อก loop
    if (!publishRec(recBuf[bufHead])) break;
    bufHead = (bufHead + 1) % BUF_N;
    bufCount--;
    Serial.printf("[buf] sent, %u left\n", bufCount);
  }
}

static void handleNodeMessage(const RxItem &it) {
  StaticJsonDocument<256> in;
  if (deserializeJson(in, it.data)) { Serial.println("[rx] bad json"); return; }
  const char *id = in["node_id"] | "";
  int idx = -1;
  for (int i = 0; i < 2; i++) if (strcmp(id, NODE_IDS[i]) == 0) idx = i;
  if (idx < 0) { Serial.printf("[rx] unknown node '%s'\n", id); return; }
  uint32_t seq = in["seq"] | 0;

  if (!esp_now_is_peer_exist(it.mac)) {
    esp_now_peer_info_t p = {};
    memcpy(p.peer_addr, it.mac, 6);
    p.channel = 0;
    p.encrypt = false;
    esp_now_add_peer(&p);
  }
  AckMsg ack = {seq};
  esp_now_send(it.mac, (uint8_t *)&ack, sizeof(ack));

  if (seq == lastSeq[idx]) { rxDup++; return; }
  lastSeq[idx] = seq;
  rxOk++;
if (in.containsKey("rh")) { lastRh[idx] = in["rh"]; lastRhAt[idx] = millis(); }
  Serial.printf("[rx] %s seq=%u type=%s\n", id, (unsigned)seq, (const char *)(in["type"] | "?"));

  Rec r = {};
  r.idx = idx;  r.seq = seq;  r.ts = nowMs();
  r.door = in["door"] | 0;
  r.flags = (in.containsKey("temp") ? 1 : 0) | (in.containsKey("rh") ? 2 : 0) | ((in["valid"] | 1) ? 4 : 0);
  if (r.flags & 1) r.temp = in["temp"];
  if (r.flags & 2) r.rh = in["rh"];
  sendRec(r);
}
static bool otaOn = false;      // also gates autoFanControl: fans stay off during an update
static bool otaTried = false;
#ifdef AUTO_FAN
static void autoFanControl() {
  uint32_t now = millis();
  if (otaOn) return;   // M7: ห้าม auto สั่งพัดลมระหว่างอัปเดตเฟิร์มแวร์
  for (int i = 0; i < 2; i++) {
    if (manualUntil[i] && (int32_t)(manualUntil[i] - now) > 0) continue;   // โหมดมือ: ไม่แตะ
    if (lastAiAt[i] && now - lastAiAt[i] < AI_ALIVE_MS) continue;          // AI คุมอยู่
    bool fresh = lastRhAt[i] && (now - lastRhAt[i] < RH_STALE_MS) && !isnan(lastRh[i]);
    if (fanState(i)) {                                    // กำลังเปิด
      if (!fresh) {
        driveFan(i, false, "fallback");
        Serial.printf("[auto] %s no fresh RH -> OFF\n", NODE_IDS[i]);
      } else if (lastRh[i] <= RH_OFF_PCT) {
        driveFan(i, false, "fallback");
        Serial.printf("[auto] %s RH %.1f <= %.0f -> OFF\n", NODE_IDS[i], lastRh[i], RH_OFF_PCT);
      }
    } else if (fresh && lastRh[i] >= RH_ON_PCT && now - fanOffAt[i] >= AUTO_RESTART_MS &&
               (int32_t)(fanRestUntil[i] - now) <= 0) {   // M7: ยังไม่พ้นเวลาพัก
      driveFan(i, true, "fallback");
      Serial.printf("[auto] %s RH %.1f >= %.0f -> ON\n", NODE_IDS[i], lastRh[i], RH_ON_PCT);
    }
  }
}
#endif
// Fail closed: ArduinoOTA treats an empty password as "no auth", so an unset or
// placeholder OTA_PASSWORD must disable OTA instead of leaving it open to the network.
static bool otaPasswordUsable() {
  return strlen(OTA_PASSWORD) > 0
      && strcmp(OTA_PASSWORD, "change-me") != 0
      && strcmp(OTA_PASSWORD, "your_OTA_Password") != 0;
}
static bool startOta() {
  if (!otaPasswordUsable()) {
    Serial.println("[ota] OTA_PASSWORD unset or placeholder in secrets.h -> OTA disabled");
    return false;
  }
  ArduinoOTA.setHostname("lensguard-gateway");
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    for (int i = 0; i < 2; i++) digitalWrite(FAN_PINS[i], LOW);   // ปิดพัดลมก่อนอัปเดต
    Serial.println("[ota] start");
  });
  ArduinoOTA.onEnd([]() { Serial.println("[ota] done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t e) { Serial.printf("[ota] error %u\n", (unsigned)e); });
  ArduinoOTA.begin();
  Serial.println("[ota] ready");
  return true;
}

void setup() {
  Serial.begin(115200);
  Serial.printf("LensGuard gateway FW %s\n", FW_VERSION);
  for (int i = 0; i < 2; i++) { pinMode(FAN_PINS[i], OUTPUT); digitalWrite(FAN_PINS[i], LOW); }
  #ifdef TEST_BOOT_BUTTON
  pinMode(BTN_PIN, INPUT_PULLUP);
  #endif
  rxQueue = xQueueCreate(16, sizeof(RxItem));
  dsA.begin(); dsA.setWaitForConversion(false); dsA.requestTemperatures();
  dsB.begin(); dsB.setWaitForConversion(false); dsB.requestTemperatures();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  Serial.print("Gateway MAC (put in the nodes' config.h): ");
  Serial.println(WiFi.macAddress());
  ensureWifi();
  for (uint32_t t0 = millis(); WiFi.status() != WL_CONNECTED && millis() - t0 < 15000; ) delay(250);
  ensureWifi();      // พิมพ์ IP และ channel เมื่อต่อสำเร็จ
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed"); ESP.restart(); }
  esp_now_register_recv_cb(onEspNowRecv);
  #ifdef USE_TLS
  net.setInsecure();     // เข้ารหัสแล้ว แต่ยังไม่ตรวจใบรับรองของเซิร์ฟเวอร์
  #endif
  mqtt.setServer(NETPIE_HOST, NETPIE_PORT);
  mqtt.setSocketTimeout(5);   // กันการอ่าน/เขียน MQTT บล็อก loop นานเกินไป (ถ้าคอมไพล์ไม่ผ่านให้ลบบรรทัดนี้)
  mqtt.setBufferSize(512);
  mqtt.setCallback(onFanCommand);
}

void loop() {
  ensureWifi();
   if (!otaTried && WiFi.status() == WL_CONNECTED) { otaTried = true; otaOn = startOta(); }
  if (otaOn) ArduinoOTA.handle();
  ensureMqtt();
  mqtt.loop();
  flushBuffer();
  #ifdef AUTO_FAN
  autoFanControl();
#endif
  #ifdef TEST_BOOT_BUTTON
  bootButtonTest();
  #endif
  for (int i = 0; i < 2; i++) {
    if (fanCmd[i] && millis() - fanOnAt[i] > FAN_MAX_ON_MS) {
      driveFan(i, false, "timeout");
      Serial.printf("[fan] %s timeout -> OFF (%lus on)\n", NODE_IDS[i], (unsigned long)(FAN_MAX_ON_MS / 1000));
      fanRestUntil[i] = millis() + FAN_REST_MS;   // M7: rest before any restart
    }
  }
  if (fanDirty && mqtt.connected()) {      // ส่งสถานะขึ้น shadow ทันทีที่เปลี่ยน
    fanDirty = false;
    StaticJsonDocument<96> fs;
    JsonObject fd = fs.createNestedObject("data");
    fd["box_A_fan"] = fanState(0);
    fd["box_B_fan"] = fanState(1);
    publishShadow(fs);
    // Fan-state CHANGE events on @msg: the AI service + dashboard parse this exact
    // format ({"node_id":"gateway","event":"fan","box":...,"value":...}) and update
    // the fan badge and Events panel. Shadow alone is invisible to the @msg-mode
    // service — that is why the dashboard badge stayed OFF while the fan ran.
    // Only on real GPIO change; the 10 s @msg heartbeat re-syncs the badge so a
    // dropped QoS0 event self-heals without spamming the Events panel.
    for (int i = 0; i < 2; i++) {
      int st = fanState(i);
      if (st == lastFanReported[i]) continue;
      lastFanReported[i] = st;
      StaticJsonDocument<192> fe;
      fe["node_id"] = "gateway";
      fe["event"]   = "fan";
      fe["box"]     = NODE_IDS[i];
      fe["value"]   = st;
      fe["detail"]  = lastFanWhy[i] ? lastFanWhy[i] : "boot";
      fe["ts"]      = nowMs();
      char fbuf[192];
      size_t fn = serializeJson(fe, fbuf, sizeof(fbuf));
      if (mqtt.publish(TOPIC_DATA, (const uint8_t *)fbuf, fn))
        Serial.printf("[fan] %s state=%d -> @msg event\n", NODE_IDS[i], st);
    }
  }
  RxItem it;
  while (xQueueReceive(rxQueue, &it, 0) == pdTRUE) handleNodeMessage(it);

  static uint32_t lastBeat = 0;
  if (millis() - lastBeat > 10000) {
    lastBeat = millis();
    static uint32_t lastNtp = 0;                       // periodic re-sync: a one-shot SNTP at boot
    if (millis() - lastNtp > 15 * 60000UL) {           // free-runs on the ESP32 crystal (~15x drift
      lastNtp = millis();                              // observed on the other board)
      configTime(7 * 3600, 0, "pool.ntp.org", "time.google.com");
    }
    StaticJsonDocument<384> hb;
    JsonObject d = hb.createNestedObject("data");
    d["gw_uptime_s"] = (uint32_t)(millis() / 1000);
    d["gw_fw"] = FW_VERSION;
    d["gw_buffered"] = bufCount;
    d["box_A_fan"] = fanState(0);         // สถานะจริงที่ขา GPIO
    d["box_B_fan"] = fanState(1);
    float tA = dsA.getTempCByIndex(0), tB = dsB.getTempCByIndex(0);   // ผลของรอบก่อน
    if (tA > -100) d["box_A_temp_ref"] = round(tA * 10) / 10.0;       // ไม่ต่อสาย = ไม่ส่งฟิลด์
    if (tB > -100) d["box_B_temp_ref"] = round(tB * 10) / 10.0;
    dsA.requestTemperatures(); dsB.requestTemperatures();             // สั่งวัดรอบถัดไป ไม่รอผล
    d["box_A_ldr"] = map(4095 - readAdcAvg(LDR_A_PIN), 0, 4095, 0, 100);
    d["box_B_ldr"] = map(4095 - readAdcAvg(LDR_B_PIN), 0, 4095, 0, 100);
    if (millis() > 120000UL) d["gw_mq135"] = readAdcAvg(MQ135_PIN);   // รออุ่นเครื่อง 2 นาที
    publishShadow(hb);

    StaticJsonDocument<384> g;             // gateway heartbeat as a @msg record
    g["node_id"] = "gateway";
    g["ts"] = nowMs();
    g["uptime_s"] = (uint32_t)(millis() / 1000);
    g["rssi"] = WiFi.RSSI();               // fills the dashboard gateway card (Wi-Fi row)
    g["free_heap"] = ESP.getFreeHeap();    // long-run robustness evidence
    g["buffered"] = (uint16_t)uxQueueMessagesWaiting(rxQueue);
    g["box_A_fan"] = fanState(0);          // สถานะจริงที่ขา GPIO — re-sync ป้ายพัดลมบน dashboard ทุก 10 วิ
    g["box_B_fan"] = fanState(1);          // (AI service + dashboard อ่านฟิลด์ fan_<box> จาก gateway record อยู่แล้ว)
    g["rx_ok"] = rxOk;                     // แพ็กเก็ตที่รับ (ซ้ำ) — กรอกแถว "Packets received" บน dashboard
    g["rx_dup"] = rxDup;
    if (tA > -100) g["box_A_temp_ref"] = round(tA * 10) / 10.0;   // DS18B20 อ้างอิงในตู้ (มีใน shadow อยู่แล้ว ส่งขึ้น @msg ด้วย)
    if (tB > -100) g["box_B_temp_ref"] = round(tB * 10) / 10.0;
    char gbuf[320];
    size_t gn = serializeJson(g, gbuf, sizeof(gbuf));
    if (mqtt.connected()) mqtt.publish(TOPIC_DATA, (const uint8_t *)gbuf, gn);
  }
  delay(5);
}

