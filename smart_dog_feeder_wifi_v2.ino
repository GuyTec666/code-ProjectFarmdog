/*
  =============================================================================
  โครงการ: เครื่องจ่ายอาหารสุนัขอัจฉริยะ (Smart Dog Feeder - ESP32 + Telegram)
  
  การแบ่งหน้าที่ของระบบ:
    1. QR Wi-Fi + Captive Portal (หน้าเว็บ):
       - สแกน QR Code เพื่อต่อ Wi-Fi "DogFeeder_AP" -> เด้งเข้าหน้าเว็บตั้งค่า Wi-Fi บ้านอัตโนมัติ
       - เชื่อมต่อและบันทึกชื่อ/รหัส Wi-Fi บ้านลงหน่วยความจำ Flash (จำค่าไว้ตลอด แม้ไฟดับ)
    2. Telegram Bot (ควบคุมและตั้งเวลา):
       - /feed          : สั่งจ่ายอาหารทันที (หมุน 8 รอบ Dewo = 1 ครั้ง)
       - /status        : ดูเวลาปัจจุบัน (NTP UTC+7), สถานะล่าสุด และตารางเวลา
       - /set1 HH:MM    : ตั้งเวลาและเปิดมื้อที่ 1 (เช่น /set1 08:30) — มี /set2, /set3
       - /on1 .. /on3   : เปิดใช้งานมื้ออาหาร
       - /off1 .. /off3 : ปิดใช้งานมื้ออาหาร
       - แจ้งเตือนเข้า Telegram อัตโนมัติเมื่อจ่ายอาหารสำเร็จ (ทั้งตั้งเวลา/ปุ่มกด/Telegram)
    3. ปุ่มกดหน้าเครื่อง (GPIO 26): กดจ่ายอาหารเองได้ตลอดเวลา (8 รอบ Dewo)

  ไลบรารีที่ต้องติดตั้งเพิ่ม (ผ่าน Arduino Library Manager):
    1. "UniversalTelegramBot" โดย Brian Lough
    2. "ArduinoJson" โดย Benoit Blanchon

  การต่อสาย (ESP32 - ใช้ขาปลอดภัยทั้งหมด):
    - Relay มอเตอร์  -> GPIO 25 (Active HIGH)
    - Dewo Switch   -> GPIO 33 (อีกขาต่อ GND, ใช้ INPUT_PULLUP)
    - ปุ่มกดจ่ายเอง  -> GPIO 26 (อีกขาต่อ GND, ใช้ INPUT_PULLUP)
    - จอ LCD I2C    -> SDA = GPIO 27, SCL = GPIO 14, VCC = 5V (VIN) หรือ 3.3V, GND = GND
    - โมดูล RTC DS3231 -> พ่วงขา SDA = GPIO 27, SCL = GPIO 14 เดียวกับจอ LCD, VCC = 3.3V, GND = GND
  =============================================================================
*/

#include <Arduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include "RTClib.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <DNSServer.h>
#include <WebServer.h>
#include <Preferences.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <time.h>

// ==========================================
// 1. ตั้งค่า Telegram Bot (ใส่ค่าของตัวเองตรงนี้)
// ==========================================
const char* BOT_TOKEN    = "9032525697:AAFV4Zs7_dBO92FlexrfwoKFYniM-wIwF5k";
const char* PAIR_PIN     = "1234"; // รหัส PIN สำหรับจับคู่บัญชี Telegram (พิมพ์ /pair 1234)
const char* BOT_USERNAME = "Petfeeder667bot"; // เช่น DogFeederBot (ใช้ทำปุ่มกดเข้าแชท Telegram)

// ==========================================
// 2. กำหนดขาเชื่อมต่อ (Pin Definitions)
// ==========================================
const int relayPin  = 23;   // รีเลย์ควบคุมมอเตอร์ (Active HIGH)
const int dewoPin   = 33;   // สวิตช์ลิมิต Dewo Switch (INPUT_PULLUP)
const int buttonPin = 26;   // ปุ่มกดจ่ายอาหารเอง (INPUT_PULLUP: กดติด LOW)

const int LCD_SDA   = 27;   // ขา SDA ของจอ LCD I2C
const int LCD_SCL   = 14;   // ขา SCL ของจอ LCD I2C

// ==========================================
// 3. ตั้งค่า Wi-Fi Hotspot (QR Code) & การจ่ายอาหาร
// ==========================================
const char* AP_SSID = "DogFeeder_AP";
const char* AP_PASS = "12345678";   // ต้องยาวอย่างน้อย 8 ตัวอักษร

const int TARGET_ROUNDS = 8;                   // 2 คลิก = จ่าย 1 ชุด (ตามที่จูนไว้)
const unsigned long EXTRA_STOP_DELAY_MS = 600; // ชดเชยหยุดตรงช่อง 600 ms (D600)
const unsigned long SAFETY_TIMEOUT_MS = 30000; // ตัดไฟอัตโนมัติหากหมุนเกิน 30 วินาที
const unsigned long DEBOUNCE_MS = 40;          // กันสัญญาณกระเด้งของสวิตช์ (ms)

// ตั้งค่า NTP เวลาประเทศไทย (UTC+7)
const long GMT_OFFSET_SEC = 7 * 3600;
const int  DAYLIGHT_OFFSET_SEC = 0;

// ==========================================
// 4. ตารางเวลาจ่ายอาหาร (3 มื้อ - รองรับทั้งทุกวัน และระบุวันปฏิทิน)
// ==========================================
struct FeedSlot {
  bool enabled;
  bool everyDay; // true = จ่ายทุกวัน, false = จ่ายเฉพาะวันที่ระบุ (year/month/day)
  int year;
  int month;
  int day;
  int hour;
  int minute;
};

const int NUM_SLOTS = 3;
FeedSlot feedSlots[NUM_SLOTS] = {
  {true, true, 2026, 1, 1,  8,  0},   // มื้อที่ 1: 08:00 น. (ทุกวัน)
  {true, true, 2026, 1, 1, 12,  0},   // มื้อที่ 2: 12:00 น. (ทุกวัน)
  {true, true, 2026, 1, 1, 18,  0}    // มื้อที่ 3: 18:00 น. (ทุกวัน)
};

// ==========================================
// ตัวแปรระบบ
// ==========================================
const byte DNS_PORT = 53;
DNSServer dnsServer;
WebServer server(80);
Preferences prefs;
LiquidCrystal_I2C lcd(0x27, 16, 2); // หากจอไม่ขึ้นตัวอักษร ลองเปลี่ยน 0x27 เป็น 0x3F
RTC_DS3231 rtc;

bool rtcAvailable = false;
bool rtcSyncedFromNtp = false;
unsigned long lastLcdUpdate = 0;

WiFiClientSecure secured_client;
UniversalTelegramBot bot(BOT_TOKEN, secured_client);

const unsigned long BOT_MTBS = 1500; // เช็คข้อความ Telegram ทุก 1.5 วินาที
unsigned long lastTimeBotRan = 0;

String homeSsid = "";
String homePass = "";
String pairedChatIds = ""; // เก็บ Chat ID ที่จับคู่แล้วในรูปแบบ ",id1,id2,"
String scannedWifiOptions = "";
bool isStaConnected = false;
unsigned long wifiLostSince = 0; // จับเวลาเมื่อสัญญาณ Wi-Fi หาย
bool isApActive = false;
unsigned long apShutdownAt = 0;
bool wifiScanInProgress = false;
bool portalRoutesRegistered = false;
bool wifiConnectPending = false;
bool pendingSaveCredentials = false;
String pendingSsid = "";
String pendingPass = "";
String wifiUiMessage = "";
unsigned long wifiConnectStartedAt = 0;
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 20000;
const unsigned long AP_SHUTDOWN_DELAY_MS = 300000;
bool lastButtonState = HIGH;
String lastFeedStatus = "ยังไม่เคยจ่ายในรอบเปิดเครื่องนี้";

// ป้องกันการจ่ายซ้ำในนาทีเดียวกัน
int lastDispensedYear   = -1;
int lastDispensedMonth  = -1;
int lastDispensedDay    = -1;
int lastDispensedHour   = -1;
int lastDispensedMinute = -1;

// ==========================================
// โหลด / บันทึกค่าลง NVS Flash (จำค่าถาวร)
// ==========================================
void loadSettings() {
  prefs.begin("feeder", true);
  for (int i = 0; i < NUM_SLOTS; i++) {
    feedSlots[i].enabled  = prefs.getBool(("en" + String(i)).c_str(), feedSlots[i].enabled);
    feedSlots[i].everyDay = prefs.getBool(("ev" + String(i)).c_str(), feedSlots[i].everyDay);
    feedSlots[i].year     = prefs.getInt(("yr" + String(i)).c_str(), feedSlots[i].year);
    feedSlots[i].month    = prefs.getInt(("mo" + String(i)).c_str(), feedSlots[i].month);
    feedSlots[i].day      = prefs.getInt(("dy" + String(i)).c_str(), feedSlots[i].day);
    feedSlots[i].hour     = prefs.getInt(("hr" + String(i)).c_str(), feedSlots[i].hour);
    feedSlots[i].minute   = prefs.getInt(("mn" + String(i)).c_str(), feedSlots[i].minute);
  }
  homeSsid = prefs.getString("ssid", "");
  homePass = prefs.getString("pass", "");
  pairedChatIds = prefs.getString("owners", "");
  prefs.end();
}

bool isAuthorized(const String& chatId) {
  return pairedChatIds.indexOf("," + chatId + ",") >= 0;
}

void addPairedChatId(const String& chatId) {
  if (isAuthorized(chatId)) return;
  if (pairedChatIds.length() == 0) {
    pairedChatIds = "," + chatId + ",";
  } else {
    pairedChatIds += chatId + ",";
  }
  prefs.begin("feeder", false);
  prefs.putString("owners", pairedChatIds);
  prefs.end();
}

void clearPairedChatIds() {
  pairedChatIds = "";
  prefs.begin("feeder", false);
  prefs.putString("owners", "");
  prefs.end();
}

void notifyAllOwners(const String& message) {
  if (!isStaConnected || pairedChatIds.length() == 0) return;
  int start = 1; // ข้าม ',' ตัวแรก
  while (start < (int)pairedChatIds.length()) {
    int comma = pairedChatIds.indexOf(',', start);
    if (comma < 0) break;
    String id = pairedChatIds.substring(start, comma);
    if (id.length() > 0) {
      bot.sendMessage(id, message, "");
    }
    start = comma + 1;
  }
}

void saveSchedule() {
  prefs.begin("feeder", false);
  for (int i = 0; i < NUM_SLOTS; i++) {
    prefs.putBool(("en" + String(i)).c_str(), feedSlots[i].enabled);
    prefs.putBool(("ev" + String(i)).c_str(), feedSlots[i].everyDay);
    prefs.putInt(("yr" + String(i)).c_str(), feedSlots[i].year);
    prefs.putInt(("mo" + String(i)).c_str(), feedSlots[i].month);
    prefs.putInt(("dy" + String(i)).c_str(), feedSlots[i].day);
    prefs.putInt(("hr" + String(i)).c_str(), feedSlots[i].hour);
    prefs.putInt(("mn" + String(i)).c_str(), feedSlots[i].minute);
  }
  prefs.end();
}

void saveHomeWifi(const String& ssid, const String& pass) {
  prefs.begin("feeder", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

// ==========================================
// เชื่อมต่อ Wi-Fi บ้าน (จากค่าที่บันทึกไว้)
// ==========================================
void beginWifiConnection(const String& ssid, const String& pass, bool saveOnSuccess) {
  if (ssid.length() == 0) return;
  pendingSsid = ssid;
  pendingPass = pass;
  pendingSaveCredentials = saveOnSuccess;
  wifiConnectPending = true;
  wifiConnectStartedAt = millis();
  wifiUiMessage = "กำลังลองเชื่อมต่อ Wi-Fi ใหม่...";
  wifiLostSince = 0;
  isStaConnected = false;
  WiFi.setAutoReconnect(true);
  WiFi.mode(isApActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.disconnect(false, false);
  WiFi.begin(pendingSsid.c_str(), pendingPass.c_str());
  Serial.printf("📶 เริ่มเชื่อมต่อ Wi-Fi (%s) แบบไม่บล็อกระบบ\n", pendingSsid.c_str());
}

void connectHomeWifi() {
  if (homeSsid.length() == 0) {
    Serial.println("ℹ️ ยังไม่มีข้อมูล Wi-Fi บ้าน กรุณาสแกน QR Wi-Fi เพื่อตั้งค่า");
    return;
  }
  beginWifiConnection(homeSsid, homePass, false);
}

void updateWifiConnection() {
  if (WiFi.status() == WL_CONNECTED) {
    const bool justConnected = !isStaConnected;
    isStaConnected = true;
    wifiLostSince = 0;
    if (wifiConnectPending) {
      if (pendingSaveCredentials) {
        homeSsid = pendingSsid;
        homePass = pendingPass;
        saveHomeWifi(homeSsid, homePass);
      }
      wifiConnectPending = false;
      pendingSaveCredentials = false;
      pendingSsid = "";
      pendingPass = "";
      wifiUiMessage = "เชื่อมต่อ Wi-Fi สำเร็จแล้ว";
      if (isApActive) apShutdownAt = millis() + AP_SHUTDOWN_DELAY_MS;
      Serial.printf("✅ เชื่อมต่อ Wi-Fi สำเร็จ! IP: %s\n", WiFi.localIP().toString().c_str());
      configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, "pool.ntp.org", "time.nist.gov");
    } else if (justConnected) {
      wifiUiMessage = "";
      if (isApActive) apShutdownAt = millis() + AP_SHUTDOWN_DELAY_MS;
      Serial.printf("✅ Wi-Fi กลับมาออนไลน์แล้ว IP: %s\n", WiFi.localIP().toString().c_str());
      configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, "pool.ntp.org", "time.nist.gov");
    }
    return;
  }
  isStaConnected = false;
  if (isApActive) apShutdownAt = 0;
  if (wifiUiMessage == "เชื่อมต่อ Wi-Fi สำเร็จแล้ว") wifiUiMessage = "";
  if (wifiConnectPending && millis() - wifiConnectStartedAt >= WIFI_CONNECT_TIMEOUT_MS) {
    bool tryPreviousNetwork = pendingSaveCredentials && homeSsid.length() > 0;
    wifiConnectPending = false;
    pendingSaveCredentials = false;
    pendingSsid = "";
    pendingPass = "";
    wifiUiMessage = "เชื่อมต่อไม่สำเร็จ ตรวจชื่อ Wi-Fi/รหัสผ่าน แล้วลองใหม่";
    Serial.println("⚠️ เชื่อมต่อ Wi-Fi ไม่สำเร็จภายในเวลาที่กำหนด; เก็บค่าเดิมไว้");
    if (tryPreviousNetwork) {
      WiFi.disconnect(false, false);
      WiFi.begin(homeSsid.c_str(), homePass.c_str());
      Serial.printf("🔁 ลองกลับไปใช้ Wi-Fi เดิม (%s)\n", homeSsid.c_str());
    }
    if (!isApActive) startCaptivePortal();
  }
}

// ==========================================
// ฟังก์ชันอ่านเวลาปัจจุบัน (RTC เป็นหลัก + ซิงค์ NTP เมื่อมีเน็ต)
// ==========================================
void syncRtcFromNtp() {
  if (!rtcAvailable || rtcSyncedFromNtp || !isStaConnected) return;
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 10)) {
    rtc.adjust(DateTime(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
                        timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec));
    rtcSyncedFromNtp = true;
    Serial.println("🕒 ซิงค์เวลาจาก NTP ลงโมดูล RTC เรียบร้อย!");
  }
}

bool getCurrentDateTime(DateTime& out) {
  if (rtcAvailable) {
    out = rtc.now();
    return true;
  }
  if (isStaConnected) {
    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 5)) {
      out = DateTime(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
                     timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
      return true;
    }
  }
  return false;
}

String getTimeString() {
  DateTime now;
  if (!getCurrentDateTime(now)) {
    return (homeSsid.length() == 0) ? "ยังไม่ได้ต่อ Wi-Fi / ไม่พบ RTC" : "กำลังซิงค์เวลา...";
  }
  char buf[32];
  snprintf(buf, sizeof(buf), "%02d/%02d/%04d %02d:%02d:%02d",
           now.day(), now.month(), now.year(), now.hour(), now.minute(), now.second());
  return String(buf);
}

// ==========================================
// สร้างข้อความสรุปสถานะ & ตารางเวลาสำหรับ Telegram
// ==========================================
String buildStatusText() {
  String msg = "🐾 สถานะเครื่องจ่ายอาหาร\n";
  msg += "🕒 เวลาปัจจุบัน: " + getTimeString() + "\n";
  msg += "📌 ล่าสุด: " + lastFeedStatus + "\n\n";
  msg += "⏰ ตารางเวลาอัตโนมัติ (8 รอบ/มื้อ):\n";
  for (int i = 0; i < NUM_SLOTS; i++) {
    char tBuf[6];
    snprintf(tBuf, sizeof(tBuf), "%02d:%02d", feedSlots[i].hour, feedSlots[i].minute);
    String datePart = feedSlots[i].everyDay
      ? "ทุกวัน"
      : String(feedSlots[i].day) + "/" + String(feedSlots[i].month) + "/" + String(feedSlots[i].year);
    msg += "• มื้อที่ " + String(i + 1) + ": " + datePart + " " + String(tBuf) + " น. [" + (feedSlots[i].enabled ? "เปิด" : "ปิด") + "]\n";
  }
  return msg;
}

// ==========================================
// ฟังก์ชันแสดงผลบนจอ LCD 16x2 (ไม่กระพริบ)
// ==========================================
void lcdPrintLines(String line1, String line2) {
  while (line1.length() < 16) line1 += " ";
  while (line2.length() < 16) line2 += " ";
  lcd.setCursor(0, 0);
  lcd.print(line1.substring(0, 16));
  lcd.setCursor(0, 1);
  lcd.print(line2.substring(0, 16));
}

String getNextFeedTimeString() {
  DateTime now;
  if (!getCurrentDateTime(now)) {
    for (int i = 0; i < NUM_SLOTS; i++) {
      if (feedSlots[i].enabled) {
        char buf[6];
        snprintf(buf, sizeof(buf), "%02d:%02d", feedSlots[i].hour, feedSlots[i].minute);
        return String(buf);
      }
    }
    return "None";
  }

  int nowMins = now.hour() * 60 + now.minute();
  int bestDiff = 24 * 60 + 1;
  int bestIdx = -1;

  for (int i = 0; i < NUM_SLOTS; i++) {
    if (!feedSlots[i].enabled) continue;
    // ถ้าเป็นวันที่ระบุ ต้องเช็คว่าวันนั้นยังไม่ผ่านไป
    if (!feedSlots[i].everyDay) {
      DateTime slotDate(feedSlots[i].year, feedSlots[i].month, feedSlots[i].day,
                        feedSlots[i].hour, feedSlots[i].minute, 0);
      if (slotDate.unixtime() < now.unixtime()) continue; // ผ่านไปแล้ว ข้าม
    }
    int slotMins = feedSlots[i].hour * 60 + feedSlots[i].minute;
    int diff = slotMins - nowMins;
    if (diff <= 0) diff += 24 * 60;
    if (diff < bestDiff) {
      bestDiff = diff;
      bestIdx = i;
    }
  }

  if (bestIdx < 0) return "Off";
  char buf[6];
  snprintf(buf, sizeof(buf), "%02d:%02d", feedSlots[bestIdx].hour, feedSlots[bestIdx].minute);
  return String(buf);
}

void updateIdleLcd() {
  if (isApActive && !isStaConnected) {
    lcdPrintLines("Scan QR Wi-Fi", "AP: DogFeeder_AP");
    return;
  }

  DateTime now;
  if (getCurrentDateTime(now)) {
    char tBuf[17];
    if (isStaConnected) {
      snprintf(tBuf, sizeof(tBuf), "Online %02d:%02d:%02d", now.hour(), now.minute(), now.second());
    } else {
      snprintf(tBuf, sizeof(tBuf), "RTC    %02d:%02d:%02d", now.hour(), now.minute(), now.second());
    }
    String l2 = "NextFeed: " + getNextFeedTimeString();
    lcdPrintLines(String(tBuf), l2);
  } else if (isStaConnected) {
    lcdPrintLines("Online Syncing..", "NextFeed: " + getNextFeedTimeString());
  } else {
    lcdPrintLines("Offline Mode", "Btn Ready (8 r)");
  }
}

// ==========================================
// ฟังก์ชันจ่ายอาหาร 1 ครั้ง (นับครบ 8 รอบ Dewo แล้วหยุด)
// ==========================================
void dispenseFeed(const char* source, const String& notifyChatId = "") {
  Serial.println("\n==========================================");
  Serial.printf(">> เริ่มจ่ายอาหาร [%s] (เป้าหมาย: %d รอบ Dewo)\n", source, TARGET_ROUNDS);

  int roundsCount = 0;
  bool lastDewoState = digitalRead(dewoPin);
  unsigned long lastTriggerTime = 0;
  unsigned long startTime = millis();
  bool success = false;

  lcdPrintLines("Feeding...", "Round: 0 / " + String(TARGET_ROUNDS));
  digitalWrite(relayPin, HIGH);

  while (true) {
    bool currentDewoState = digitalRead(dewoPin);
    unsigned long nowMs = millis();

    // เปลี่ยนจาก (HIGH -> LOW) เป็น (LOW -> HIGH) เพื่อให้นับและหยุดตอน "ปล่อยสวิตช์"
    if (lastDewoState == LOW && currentDewoState == HIGH) {
      if (nowMs - lastTriggerTime > DEBOUNCE_MS) {
        delay(15); // รอเช็กซ้ำ 15ms ว่าปล่อยจริง ไม่ใช่ไฟกวน
        if (digitalRead(dewoPin) == HIGH) {
          roundsCount++;
          lastTriggerTime = millis();
          Serial.printf("   [Dewo] รอบที่ %d / %d\n", roundsCount, TARGET_ROUNDS);
          lcdPrintLines("Feeding...", "Round: " + String(roundsCount) + " / " + String(TARGET_ROUNDS));
        }
      }
    }
    lastDewoState = currentDewoState;

    if (roundsCount >= TARGET_ROUNDS) {
      delay(EXTRA_STOP_DELAY_MS); // <--- เพิ่มบรรทัดนี้เพื่อรอชดเชย 600 ms ก่อนตัดไฟ
      digitalWrite(relayPin, LOW);
      success = true;
      Serial.printf("🎉 [สำเร็จ] หมุนครบ %d รอบแล้ว! หยุดมอเตอร์เรียบร้อย\n", TARGET_ROUNDS);
      lastFeedStatus = String(source) + " สำเร็จ (" + String(roundsCount) + "/" + String(TARGET_ROUNDS) + " รอบ)";
      lcdPrintLines("Feed Complete!", String(roundsCount) + " / " + String(TARGET_ROUNDS) + " Rounds");
      break;
    }

    if (nowMs - startTime > SAFETY_TIMEOUT_MS) {
      digitalWrite(relayPin, LOW);
      success = false;
      Serial.printf("❌ [SAFETY CUTOFF] เกิน %lu วินาที (นับได้ %d/%d รอบ) ตัดไฟมอเตอร์!\n",
                    SAFETY_TIMEOUT_MS / 1000, roundsCount, TARGET_ROUNDS);
      lastFeedStatus = String(source) + " ตัดหยุดฉุกเฉิน (" + String(roundsCount) + "/" + String(TARGET_ROUNDS) + " รอบ)";
      lcdPrintLines("Safety Timeout!", String(roundsCount) + " / " + String(TARGET_ROUNDS) + " Rounds");
      break;
    }

    delay(5);
  }

  Serial.println("==========================================\n");
  delay(1500);
  updateIdleLcd();

  // ส่งแจ้งเตือนเข้า Telegram
  if (isStaConnected) {
    String reply = success
      ? "✅ จ่ายอาหารสำเร็จ! (" + String(source) + ")\nหมุนครบ " + String(roundsCount) + " รอบ\n🕒 " + getTimeString()
      : "⚠️ หยุดฉุกเฉิน! (" + String(source) + ")\nหมุนได้ " + String(roundsCount) + "/" + String(TARGET_ROUNDS) + " รอบ (เกินเวลา 30 วิ)";

    if (notifyChatId.length() > 0) {
      bot.sendMessage(notifyChatId, reply, "");
    } else {
      notifyAllOwners(reply);
    }
  }
}

// ==========================================
// เมนูปุ่มกด Telegram (Reply Keyboard & Inline Keyboard)
// ==========================================
void sendMainMenu(const String& chat_id, const String& text) {
  String kb = "["
    "[\"🍽️ จ่ายอาหารทันที\", \"📊 เช็คสถานะ\"],"
    "[\"⏰ ตั้งเวลาอาหาร\", \"📶 เปลี่ยน Wi-Fi\"],"
    "[\"🔄 รีเซ็ตสิทธิ์\"]"
  "]";
  bot.sendMessageWithReplyKeyboard(chat_id, text, "", kb, true);
}

void sendScheduleMenu(const String& chat_id) {
  String kb = "[";
  for (int i = 0; i < NUM_SLOTS; i++) {
    char tBuf[6];
    snprintf(tBuf, sizeof(tBuf), "%02d:%02d", feedSlots[i].hour, feedSlots[i].minute);
    String datePart = feedSlots[i].everyDay
      ? "ทุกวัน"
      : String(feedSlots[i].day) + "/" + String(feedSlots[i].month) + "/" + String(feedSlots[i].year);
    String label = "มื้อ " + String(i + 1) + ": " + datePart + " " + String(tBuf) + (feedSlots[i].enabled ? " ✅" : " 🔕");
    kb += "[{\"text\":\"" + label + "\",\"callback_data\":\"edit_" + String(i) + "\"}]";
    if (i < NUM_SLOTS - 1) kb += ",";
  }
  kb += "]";
  bot.sendMessageWithInlineKeyboard(chat_id, "⏰ กดเลือกมื้ออาหารที่ต้องการตั้งเวลา:", "", kb);
}

void sendSlotEditor(const String& chat_id, int idx) {
  char tBuf[6];
  snprintf(tBuf, sizeof(tBuf), "%02d:%02d", feedSlots[idx].hour, feedSlots[idx].minute);
  String statusStr = feedSlots[idx].enabled ? "เปิดใช้งาน ✅" : "ปิดอยู่ 🔕";
  String dateStr = feedSlots[idx].everyDay
    ? "📅 ทุกวัน"
    : "📅 " + String(feedSlots[idx].day) + "/" + String(feedSlots[idx].month) + "/" + String(feedSlots[idx].year);

  String msg = "🛠️ แก้ไขมื้อที่ " + String(idx + 1) + "\n";
  msg += dateStr + "\n";
  msg += "🕒 เวลา: " + String(tBuf) + " น.\n";
  msg += "📌 สถานะ: " + statusStr;

  String sIdx = String(idx);

  // สร้างปุ่มตามโหมด: ถ้าเป็น "เฉพาะวัน" จะแสดงปุ่มปรับวัน/เดือน/ปี
  String kb = "[";

  // แถว 1: ปรับวัน (แสดงเฉพาะโหมดเลือกวัน)
  if (!feedSlots[idx].everyDay) {
    kb += "[{\"text\":\"➖ วัน\",\"callback_data\":\"subd_" + sIdx + "\"},{\"text\":\"📆 " + String(feedSlots[idx].day) + " วัน\",\"callback_data\":\"nop\"},{\"text\":\"➕ วัน\",\"callback_data\":\"addd_" + sIdx + "\"}],";
    // แถว 2: ปรับเดือน
    kb += "[{\"text\":\"➖ เดือน\",\"callback_data\":\"subM_" + sIdx + "\"},{\"text\":\"📆 " + String(feedSlots[idx].month) + " เดือน\",\"callback_data\":\"nop\"},{\"text\":\"➕ เดือน\",\"callback_data\":\"addM_" + sIdx + "\"}],";
    // แถว 3: ปรับปี
    kb += "[{\"text\":\"➖ ปี\",\"callback_data\":\"suby_" + sIdx + "\"},{\"text\":\"📆 " + String(feedSlots[idx].year) + "\",\"callback_data\":\"nop\"},{\"text\":\"➕ ปี\",\"callback_data\":\"addy_" + sIdx + "\"}],";
  }

  // แถวปรับชั่วโมง
  kb += "[{\"text\":\"➖ 1 ชม.\",\"callback_data\":\"subh_" + sIdx + "\"},{\"text\":\"➕ 1 ชม.\",\"callback_data\":\"addh_" + sIdx + "\"}],";
  // แถวปรับนาที
  kb += "[{\"text\":\"➖ 10 นาที\",\"callback_data\":\"subm_" + sIdx + "\"},{\"text\":\"➕ 10 นาที\",\"callback_data\":\"addm_" + sIdx + "\"}],";
  // แถว toggle ทุกวัน / เฉพาะวัน
  String tglLabel = feedSlots[idx].everyDay ? "📅 เปลี่ยนเป็น → เฉพาะวันที่" : "🔄 เปลี่ยนเป็น → ทุกวัน";
  kb += "[{\"text\":\"" + tglLabel + "\",\"callback_data\":\"tgled_" + sIdx + "\"}],";
  // แถวเปิด/ปิด
  kb += "[{\"text\":\"🔔 เปิด / 🔕 ปิด มื้อนี้\",\"callback_data\":\"tgl_" + sIdx + "\"}],";
  // แถวกลับ
  kb += "[{\"text\":\"⬅️ กลับหน้าตารางเวลา\",\"callback_data\":\"menu_sched\"}]";
  kb += "]";

  bot.sendMessageWithInlineKeyboard(chat_id, msg, "", kb);
}

// ==========================================
// จัดการคำสั่งจาก Telegram Bot (ปุ่มกด + ข้อความ)
// ==========================================
void handleNewMessages(int numNewMessages) {
  for (int i = 0; i < numNewMessages; i++) {
    String chat_id = String(bot.messages[i].chat_id);
    String type    = String(bot.messages[i].type);
    String text    = bot.messages[i].text;
    text.trim();

    Serial.printf("📩 Telegram [%s] จาก Chat ID: %s | ข้อความ: %s\n", type.c_str(), chat_id.c_str(), text.c_str());

    // 1. จัดการปุ่มกด Inline Keyboard (callback_query)
    if (type == "callback_query") {
      if (!isAuthorized(chat_id)) {
        bot.sendMessage(chat_id, "🔒 กรุณาพิมพ์ /pair 1234 เพื่อยืนยันตัวตนก่อน", "");
        continue;
      }

      if (text == "menu_sched") {
        sendScheduleMenu(chat_id);
      } else if (text.startsWith("edit_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) sendSlotEditor(chat_id, idx);
      } else if (text.startsWith("addh_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].hour = (feedSlots[idx].hour + 1) % 24;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("subh_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].hour = (feedSlots[idx].hour + 23) % 24;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("addm_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].minute = (feedSlots[idx].minute + 10) % 60;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("subm_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].minute = (feedSlots[idx].minute + 50) % 60;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("tgl_")) {
        int idx = text.substring(4).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].enabled = !feedSlots[idx].enabled;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      }
      // --- ปุ่มปฏิทิน: ปรับวัน/เดือน/ปี + toggle ทุกวัน ---
      else if (text.startsWith("addd_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].day++;
          // จำนวนวันในแต่ละเดือน (ไม่ต้องแม่นปีอธิกสุรทิน เอาแบบง่าย)
          int daysInMonth[] = {31,28,31,30,31,30,31,31,30,31,30,31};
          int m = feedSlots[idx].month;
          int maxD = (m >= 1 && m <= 12) ? daysInMonth[m - 1] : 31;
          if (m == 2 && feedSlots[idx].year % 4 == 0) maxD = 29; // ปีอธิกสุรทิน
          if (feedSlots[idx].day > maxD) feedSlots[idx].day = 1;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("subd_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].day--;
          if (feedSlots[idx].day < 1) {
            int daysInMonth[] = {31,28,31,30,31,30,31,31,30,31,30,31};
            int m = feedSlots[idx].month;
            int maxD = (m >= 1 && m <= 12) ? daysInMonth[m - 1] : 31;
            if (m == 2 && feedSlots[idx].year % 4 == 0) maxD = 29;
            feedSlots[idx].day = maxD;
          }
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("addM_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].month++;
          if (feedSlots[idx].month > 12) feedSlots[idx].month = 1;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("subM_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].month--;
          if (feedSlots[idx].month < 1) feedSlots[idx].month = 12;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("addy_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].year++;
          if (feedSlots[idx].year > 2099) feedSlots[idx].year = 2024;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("suby_")) {
        int idx = text.substring(5).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].year--;
          if (feedSlots[idx].year < 2024) feedSlots[idx].year = 2099;
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      } else if (text.startsWith("tgled_")) {
        int idx = text.substring(6).toInt();
        if (idx >= 0 && idx < NUM_SLOTS) {
          feedSlots[idx].everyDay = !feedSlots[idx].everyDay;
          // ถ้าสลับเป็น "เฉพาะวัน" ให้ตั้งค่าเริ่มต้นเป็นวันนี้
          if (!feedSlots[idx].everyDay) {
            DateTime now;
            if (getCurrentDateTime(now)) {
              feedSlots[idx].year  = now.year();
              feedSlots[idx].month = now.month();
              feedSlots[idx].day   = now.day();
            }
          }
          saveSchedule();
          sendSlotEditor(chat_id, idx);
        }
      }
      continue;
    }

    // 2. คำสั่งจับคู่ด้วย PIN (ทุกคนพิมพ์ได้เพื่อขอรับสิทธิ์)
    if (text.startsWith("/pair")) {
      String pinInput = "";
      int spaceIdx = text.indexOf(' ');
      if (spaceIdx > 0) {
        pinInput = text.substring(spaceIdx + 1);
        pinInput.trim();
      }

      if (pinInput == String(PAIR_PIN)) {
        addPairedChatId(chat_id);
        sendMainMenu(chat_id, "✅ จับคู่สำเร็จ! เลือกกดปุ่มเมนูด้านล่างได้เลยครับ 👇");
      } else {
        bot.sendMessage(chat_id, "❌ รหัส PIN ไม่ถูกต้อง\nตัวอย่างการจับคู่: /pair 1234", "");
      }
      continue;
    }

    // 3. ตรวจสอบสิทธิ์ (ต้องจับคู่ด้วย /pair 1234 ก่อน)
    if (!isAuthorized(chat_id)) {
      bot.sendMessage(chat_id, "🔒 บัญชีนี้ยังไม่ได้จับคู่กับเครื่อง\nกรุณาพิมพ์ /pair 1234 เพื่อยืนยันตัวตนก่อนใช้งาน", "");
      continue;
    }

    // 4. จัดการปุ่มกดเมนูหลัก (Reply Keyboard) และคำสั่งข้อความ
    if (text == "/start" || text == "/help") {
      sendMainMenu(chat_id, "🐾 ยินดีต้อนรับสู่ Smart Dog Feeder!\nกดเลือกปุ่มเมนูด้านล่างเพื่อสั่งงานได้เลยครับ 👇");
    }
    else if (text == "🔄 รีเซ็ตสิทธิ์" || text == "/reset_owner") {
      bot.sendMessage(chat_id, "🔄 ล้างสิทธิ์บัญชีที่จับคู่ทั้งหมดแล้ว (ผู้ใช้ใหม่ต้องพิมพ์ /pair 1234 ใหม่)", "");
      clearPairedChatIds();
    }
    else if (text == "🍽️ จ่ายอาหารทันที" || text == "/feed") {
      bot.sendMessage(chat_id, "🍽️ กำลังสั่งหมุนจ่ายอาหาร (8 รอบ)...", "");
      dispenseFeed("Telegram", chat_id);
    }
    else if (text == "📊 เช็คสถานะ" || text == "/status") {
      bot.sendMessage(chat_id, buildStatusText(), "");
    }
    else if (text == "📶 เปลี่ยน Wi-Fi" || text == "/wifi") {
      startCaptivePortal();
      bot.sendMessage(chat_id,
        "📶 เปิดโหมดตั้งค่า Wi-Fi แล้ว\nเชื่อมมือถือกับเครือข่าย DogFeeder_AP (รหัส 12345678) แล้วเปิด http://192.168.4.1\nระหว่างนี้เครื่องยังลองเชื่อม Wi-Fi เดิมให้อัตโนมัติ",
        "");
    }
    else if (text == "⏰ ตั้งเวลาอาหาร") {
      sendScheduleMenu(chat_id);
    }
    else if (text.startsWith("/set")) {
      // รูปแบบ: /set1 08:30
      int slotIdx = text.substring(4, 5).toInt() - 1;
      int spaceIdx = text.indexOf(' ');
      if (slotIdx >= 0 && slotIdx < NUM_SLOTS && spaceIdx > 0) {
        String timePart = text.substring(spaceIdx + 1);
        timePart.trim();
        int colonIdx = timePart.indexOf(':');
        if (colonIdx > 0) {
          int hr = timePart.substring(0, colonIdx).toInt();
          int mn = timePart.substring(colonIdx + 1).toInt();
          if (hr >= 0 && hr <= 23 && mn >= 0 && mn <= 59) {
            feedSlots[slotIdx].enabled = true;
            feedSlots[slotIdx].hour    = hr;
            feedSlots[slotIdx].minute  = mn;
            saveSchedule();

            char tBuf[6];
            snprintf(tBuf, sizeof(tBuf), "%02d:%02d", hr, mn);
            bot.sendMessage(chat_id, "✅ ตั้งเวลามื้อที่ " + String(slotIdx + 1) + " เป็น " + String(tBuf) + " น. (เปิดใช้งานแล้ว)", "");
            continue;
          }
        }
      }
      bot.sendMessage(chat_id, "❌ รูปแบบไม่ถูกต้อง ตัวอย่าง: /set1 08:30", "");
    }
    else if (text.startsWith("/on") && text.length() == 4) {
      int slotIdx = text.substring(3, 4).toInt() - 1;
      if (slotIdx >= 0 && slotIdx < NUM_SLOTS) {
        feedSlots[slotIdx].enabled = true;
        saveSchedule();
        bot.sendMessage(chat_id, "✅ เปิดมื้อที่ " + String(slotIdx + 1) + " แล้ว", "");
      }
    }
    else if (text.startsWith("/off") && text.length() == 5) {
      int slotIdx = text.substring(4, 5).toInt() - 1;
      if (slotIdx >= 0 && slotIdx < NUM_SLOTS) {
        feedSlots[slotIdx].enabled = false;
        saveSchedule();
        bot.sendMessage(chat_id, "🔕 ปิดมื้อที่ " + String(slotIdx + 1) + " แล้ว", "");
      }
    }
    else {
      bot.sendMessage(chat_id, "ไม่รู้จักคำสั่ง พิมพ์ /help เพื่อดูรายการคำสั่ง", "");
    }
  }
}

// ==========================================
// สแกนหา Wi-Fi ใกล้เคียงสำหรับแสดงให้เลือกบนหน้าเว็บ
// ==========================================
String escapeHtml(const String& value) {
  String out;
  out.reserve(value.length() + 8);
  for (size_t i = 0; i < value.length(); i++) {
    switch (value[i]) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '\"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += value[i]; break;
    }
  }
  return out;
}

void startNearbyWifiScan() {
  if (wifiScanInProgress) return;
  scannedWifiOptions = "<option value=''>กำลังสแกนเครือข่าย...</option>";
  WiFi.scanDelete();
  int result = WiFi.scanNetworks(true, true);
  if (result == WIFI_SCAN_RUNNING) {
    wifiScanInProgress = true;
    Serial.println("🔍 เริ่มสแกน Wi-Fi แบบไม่บล็อกหน้าเว็บ");
  } else {
    wifiScanInProgress = false;
    scannedWifiOptions = "<option value=''>เริ่มสแกนไม่สำเร็จ กดสแกนใหม่</option>";
    Serial.printf("⚠️ เริ่มสแกน Wi-Fi ไม่สำเร็จ: %d\n", result);
  }
}

void collectWifiScanResults(int n) {
  scannedWifiOptions = "";
  int visibleNetworks = 0;
  if (n > 0) {
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;
      bool duplicate = false;
      for (int j = 0; j < i; j++) {
        if (WiFi.SSID(j) == ssid) { duplicate = true; break; }
      }
      if (duplicate) continue;
      int quality = constrain(2 * (WiFi.RSSI(i) + 100), 0, 100);
      String escaped = escapeHtml(ssid);
      String selected = (ssid == homeSsid) ? " selected" : "";
      scannedWifiOptions += "<option value=\"" + escaped + "\"" + selected + ">" + escaped + " (" + String(quality) + "%)</option>";
      visibleNetworks++;
    }
  }
  if (visibleNetworks == 0) scannedWifiOptions = "<option value=''>ไม่พบเครือข่ายที่แสดงชื่อได้ (พิมพ์ชื่อเองได้)</option>";
  WiFi.scanDelete();
  wifiScanInProgress = false;
  Serial.printf("✅ สแกน Wi-Fi เสร็จ พบ %d เครือข่ายที่แสดงได้\n", visibleNetworks);
}

void updateWifiScan() {
  if (!wifiScanInProgress) return;
  int result = WiFi.scanComplete();
  if (result == WIFI_SCAN_RUNNING) return;
  if (result == WIFI_SCAN_FAILED) {
    wifiScanInProgress = false;
    scannedWifiOptions = "<option value=''>สแกนไม่สำเร็จ กดสแกนใหม่</option>";
    WiFi.scanDelete();
    Serial.println("⚠️ สแกน Wi-Fi ล้มเหลว");
    return;
  }
  collectWifiScanResults(result);
}

// ==========================================
// หน้าเว็บ Captive Portal (เลือก Wi-Fi บ้าน + ใส่รหัส)
// ==========================================
void handleRoot() {
  if (scannedWifiOptions.length() == 0) scannedWifiOptions = "<option value=''>กดสแกนใหม่เพื่อค้นหาเครือข่าย</option>";
  String wifiStatus = isStaConnected
    ? "<span style='color:#34d399'>ออนไลน์แล้ว (" + escapeHtml(homeSsid) + ") | IP: " + WiFi.localIP().toString() + "</span>"
    : ((wifiConnectPending || wifiUiMessage.length() > 0)
        ? "<span style='color:#fbbf24'>" + escapeHtml(wifiUiMessage) + "</span>"
        : (homeSsid.length() > 0
            ? "<span style='color:#fbbf24'>ออฟไลน์ (" + escapeHtml(homeSsid) + ")</span>"
            : "<span style='color:#f87171'>ยังไม่ได้ตั้งค่า Wi-Fi บ้าน</span>"));

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="th">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>ตั้งค่า Wi-Fi - Smart Dog Feeder</title>
  <style>
    body { font-family: sans-serif; background: #0f172a; color: #f8fafc; margin: 0; padding: 16px; }
    .box { max-width: 420px; margin: auto; background: #1e293b; padding: 20px; border-radius: 14px; }
    h2 { margin: 0 0 10px 0; color: #38bdf8; font-size: 20px; }
    .info { background: #0f172a; padding: 12px; border-radius: 8px; margin-bottom: 16px; font-size: 13.5px; line-height: 1.6; }
    label { display: block; margin-top: 12px; font-size: 14px; color: #cbd5e1; }
    select, input[type="text"], input[type="password"] {
      width: 100%; padding: 10px; margin-top: 6px; border-radius: 8px; border: 1px solid #475569; background: #0f172a; color: white; font-size: 15px; box-sizing: border-box;
    }
    .row-flex { display: flex; gap: 8px; align-items: center; margin-top: 6px; }
    .row-flex select { margin-top: 0; flex: 1; }
    .btn-scan { padding: 10px 12px; border: none; border-radius: 8px; background: #475569; color: white; font-size: 13px; cursor: pointer; white-space: nowrap; text-decoration: none; }
    .btn { display: block; width: 100%; padding: 13px; margin-top: 16px; border: none; border-radius: 8px; font-size: 15px; font-weight: bold; cursor: pointer; background: #3b82f6; color: white; }
    .show-pw { display: flex; align-items: center; gap: 6px; margin-top: 8px; font-size: 13px; color: #94a3b8; cursor: pointer; }
    .note { margin-top: 14px; font-size: 12.5px; color: #94a3b8; line-height: 1.5; }
  </style>
</head>
<body>
  <div class="box">
    <h2>📶 เลือก Wi-Fi บ้านเพื่อออนไลน์</h2>
    <div class="info">
      <div><b>สถานะระบบ:</b> )rawliteral" + wifiStatus + R"rawliteral(</div>
      <div><b>เวลาปัจจุบัน:</b> )rawliteral" + getTimeString() + R"rawliteral(</div>
    </div>

    <form action="/wifi" method="POST">
      <label>เลือกชื่อ Wi-Fi บ้าน (รองรับ 2.4GHz)</label>
      <div class="row-flex">
        <select name="ssid" id="ssidSelect">
          )rawliteral" + scannedWifiOptions + R"rawliteral(
        </select>
        <a href="/scan" class="btn-scan">🔄 สแกนใหม่</a>
      </div>

      <label>หรือพิมพ์ชื่อ Wi-Fi เอง (กรณีซ่อนชื่อ Wi-Fi)</label>
      <input type="text" name="custom_ssid" placeholder="เว้นว่างไว้ถ้าเลือกจากด้านบนแล้ว">

      <label>รหัสผ่าน Wi-Fi</label>
      <input type="password" id="pwInput" name="pass" placeholder="ใส่รหัสผ่าน Wi-Fi">
      <label class="show-pw">
        <input type="checkbox" onclick="document.getElementById('pwInput').type = this.checked ? 'text' : 'password'"> แสดงรหัสผ่าน
      </label>

      <button class="btn" type="submit">🔗 เชื่อมต่อและบันทึก Wi-Fi</button>
    </form>

    <div class="note">
      * ระบบจะจำชื่อและรหัส Wi-Fi ไว้ในตัวเครื่องตลอดไป<br>
      * เมื่อออนไลน์แล้ว สามารถสั่งจ่ายอาหารและตั้งเวลาผ่าน <b>Telegram Bot</b> ได้ทันที
    </div>
  </div>
  )rawliteral" + String(wifiScanInProgress ? "<script>setTimeout(()=>location.reload(),2500);</script>" : "") + R"rawliteral(
</body>
</html>
)rawliteral";
  server.send(200, "text/html", html);
}

void handleScan() {
  startNearbyWifiScan();
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleCaptiveRedirect() {
  server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
  server.send(302, "text/plain", "");
}

void handleSaveWifi() {
  String selectedSsid = server.arg("ssid");
  String customSsid   = server.arg("custom_ssid");
  String newPass      = server.arg("pass");
  customSsid.trim();
  selectedSsid.trim();
  String newSsid = customSsid.length() > 0 ? customSsid : selectedSsid;
  if (newSsid.length() == 0) {
    server.send(400, "text/html; charset=utf-8", "<meta charset='utf-8'><p>กรุณาเลือกหรือพิมพ์ชื่อ Wi-Fi</p><a href='/'>กลับ</a>");
    return;
  }
  wifiUiMessage = "กำลังลองเชื่อมต่อ Wi-Fi ใหม่...";
  beginWifiConnection(newSsid, newPass, true);
  server.send(200, "text/html; charset=utf-8",
    "<!doctype html><html lang='th'><meta charset='utf-8'><meta name='viewport' content='width=device-width'><title>กำลังเชื่อมต่อ</title>"
    "<body style='font-family:sans-serif;background:#0f172a;color:white;padding:24px'><h2>กำลังลองเชื่อมต่อ Wi-Fi</h2>"
    "<p>โปรดรอสักครู่ หน้านี้จะกลับไปแสดงสถานะการเชื่อมต่อ</p><p><a style='color:#7dd3fc' href='/'>เปิดหน้าสถานะ</a></p>"
    "<script>setTimeout(()=>location.href='/',4000)</script></body></html>");
}

void startCaptivePortal() {
  if (isApActive) {
    apShutdownAt = 0;
    return;
  }
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);
  bool apStarted = WiFi.softAP(AP_SSID, AP_PASS);
  delay(100);
  if (!apStarted) Serial.println("⚠️ เปิด AP ไม่สำเร็จ");
  Serial.printf("📡 เปิด Wi-Fi ตั้งค่า: %s | IP: %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
  scannedWifiOptions = "<option value=''>กำลังสแกนเครือข่าย...</option>";
  startNearbyWifiScan();
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
  if (!portalRoutesRegistered) {
    server.on("/", HTTP_GET, handleRoot);
    server.on("/scan", HTTP_GET, handleScan);
    server.on("/wifi", HTTP_POST, handleSaveWifi);
    server.on("/generate_204", HTTP_GET, handleCaptiveRedirect);
    server.on("/hotspot-detect.html", HTTP_GET, handleCaptiveRedirect);
    server.on("/connecttest.txt", HTTP_GET, handleCaptiveRedirect);
    server.onNotFound(handleCaptiveRedirect);
    portalRoutesRegistered = true;
  }
  server.begin();
  isApActive = true;
  apShutdownAt = 0;
}

void stopCaptivePortal() {
  if (!isApActive) return;
  Serial.println("🔒 ปิด Wi-Fi Hotspot (DogFeeder_AP) แล้ว เข้าสู่โหมดออนไลน์เต็มรูปแบบ");
  dnsServer.stop();
  server.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  isApActive = false;
  apShutdownAt = 0;
}

// ==========================================
// ตรวจสอบปุ่มกดจ่ายเอง (Physical Button)
// ==========================================
void checkManualButton() {
  bool currentButtonState = digitalRead(buttonPin);
  if (lastButtonState == HIGH && currentButtonState == LOW) {
    delay(50);
    if (digitalRead(buttonPin) == LOW) {
      dispenseFeed("ปุ่มกดหน้าเครื่อง");
      while (digitalRead(buttonPin) == LOW) {
        delay(20);
      }
    }
  }
  lastButtonState = currentButtonState;
}

// ==========================================
// Setup
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(500);

  Serial.println("\n==========================================");
  Serial.println("  Smart Dog Feeder (QR Wi-Fi + Telegram)");
  Serial.println("==========================================");

  pinMode(relayPin, OUTPUT);
  digitalWrite(relayPin, LOW);
  pinMode(dewoPin, INPUT_PULLUP);
  pinMode(buttonPin, INPUT_PULLUP);

  // เริ่มต้นจอ LCD I2C (SDA=27, SCL=14)
  Wire.begin(LCD_SDA, LCD_SCL);
  lcd.init();
  lcd.backlight();
  lcdPrintLines("Smart DogFeeder", "Starting...");

  // เริ่มต้นโมดูล RTC DS3231 (พ่วง I2C เดียวกับ LCD)
  rtcAvailable = rtc.begin();
  if (rtcAvailable) {
    if (rtc.lostPower()) {
      // ถ้าแบตเตอรี่ RTC หมด ตั้งเวลาเริ่มต้นจากเวลาคอมไพล์
      rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
      Serial.println("⚠️ RTC เสียแบต → ตั้งเวลาจากเวลาคอมไพล์ชั่วคราว");
    }
    Serial.println("✅ โมดูล RTC DS3231 พร้อมใช้งาน");
  } else {
    Serial.println("⚠️ ไม่พบโมดูล RTC DS3231 → ใช้เวลาจาก NTP อย่างเดียว");
  }

  // โหลด Wi-Fi บ้าน และตารางเวลาที่จำไว้ใน Flash
  loadSettings();

  // ตั้งค่า SSL สำหรับ Telegram
  secured_client.setInsecure();

  // เริ่มเชื่อมต่อ Wi-Fi เดิมแบบไม่บล็อก หากยังไม่พร้อมจะเปิด AP ให้ตั้งค่า
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (homeSsid.length() > 0) connectHomeWifi();
  else startCaptivePortal();
  updateIdleLcd();
}

// ==========================================
// Loop
// ==========================================
void loop() {
  updateWifiConnection();
  updateWifiScan();

  // 1. Captive Portal & Web Server (ทำงานเฉพาะตอนเปิด Hotspot ตั้งค่า Wi-Fi)
  if (isApActive) {
    dnsServer.processNextRequest();
    server.handleClient();

    // ปิด Hotspot อัตโนมัติ 5 นาทีหลังเชื่อม Wi-Fi สำเร็จ
    if (apShutdownAt > 0 && millis() >= apShutdownAt) {
      stopCaptivePortal();
    }
  }

  // 2. เช็คปุ่มกดจ่ายเอง (GPIO 26)
  checkManualButton();

  // 3. หาก Wi-Fi หลุด รอให้ระบบลองต่ออัตโนมัติก่อน แล้วเปิด AP สำหรับตั้งค่า
  if (!isStaConnected && !wifiConnectPending && homeSsid.length() > 0 && !isApActive) {
    if (wifiLostSince == 0) wifiLostSince = millis();
    else if (millis() - wifiLostSince >= 20000) {
      Serial.println("⚠️ Wi-Fi ยังไม่กลับมา เปิด AP ให้เลือกเครือข่ายใหม่ (ยังคงลองต่อ SSID เดิม)");
      startCaptivePortal();
      wifiLostSince = 0;
    }
  } else if (isStaConnected) {
    wifiLostSince = 0;
  }


  // อัปเดตสถานะจอ LCD ทุก 1 วินาที
  if (millis() - lastLcdUpdate >= 1000) {
    lastLcdUpdate = millis();
    updateIdleLcd();
  }

    if (isStaConnected) {
    // ซิงค์เวลาจาก NTP ลงโมดูล RTC อัตโนมัติ (ทำ 1 ครั้งต่อการต่อเน็ต)
    syncRtcFromNtp();

    // 3.1 เช็คข้อความคำสั่งจาก Telegram Bot
    if (millis() - lastTimeBotRan > BOT_MTBS) {
      int numNewMessages = bot.getUpdates(bot.last_message_received + 1);
      while (numNewMessages) {
        handleNewMessages(numNewMessages);
        numNewMessages = bot.getUpdates(bot.last_message_received + 1);
      }
      lastTimeBotRan = millis();
    }
  }

  // 3.2 เช็คเวลาจ่ายอาหารอัตโนมัติ (ทำงานได้ทั้งตอนมีเน็ต และตอนเน็ตหลุดผ่าน RTC)
  DateTime now;
  if (getCurrentDateTime(now)) {
    for (int i = 0; i < NUM_SLOTS; i++) {
      if (!feedSlots[i].enabled) continue;

      // เช็ควันที่ (ถ้าตั้งเป็นทุกวัน หรือ ตรงกับ วัน/เดือน/ปี ที่ตั้งไว้)
      bool dateMatch = feedSlots[i].everyDay ||
                       (now.year()  == feedSlots[i].year &&
                        now.month() == feedSlots[i].month &&
                        now.day()   == feedSlots[i].day);

      if (dateMatch &&
          now.hour()   == feedSlots[i].hour &&
          now.minute() == feedSlots[i].minute) {

        if (lastDispensedYear   != now.year()  ||
            lastDispensedMonth  != now.month() ||
            lastDispensedDay    != now.day()   ||
            lastDispensedHour   != now.hour()  ||
            lastDispensedMinute != now.minute()) {

          lastDispensedYear   = now.year();
          lastDispensedMonth  = now.month();
          lastDispensedDay    = now.day();
          lastDispensedHour   = now.hour();
          lastDispensedMinute = now.minute();

          Serial.printf("\n⏰ ถึงเวลาจ่ายอาหารมื้อที่ %d (%02d:%02d น.)!\n",
                        i + 1, now.hour(), now.minute());
          dispenseFeed("ตั้งเวลาอัตโนมัติ");
        }
      }
    }
  }

  delay(10);
}
