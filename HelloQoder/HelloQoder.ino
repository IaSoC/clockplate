#include <M5Unified.h>
#include <WiFi.h>
#include <esp_sntp.h>
#include <time.h>
#include <ArduinoJson.h>
#include <Preferences.h>

#include "secrets.h"

static const char* TZ_INFO = "CST-8";
static const char* NTP1 = "ntp.aliyun.com";
static const char* NTP2 = "ntp.tencent.com";
static const char* NTP3 = "cn.pool.ntp.org";
static const time_t TIME_VALID = 1700000000;  // 2023-11-15, anything earlier means unsynced

static bool wifiOk = false;
static bool ntpOk = false;
static bool timeOk = false;
static uint32_t lastRtcWrite = 0;
static int lastDay = -1;
static int lastSecond = -1;

// ---- card rack ----
static const int MAX_CARDS = 8;
static const int MAX_SESSIONS = 8;
struct Session {
  time_t start = 0;
  time_t end = 0;  // 0 = still running
};
struct Card {
  bool used = false;
  char id[32] = "";
  char type[16] = "";
  char title[96] = "";  // UTF-8
  bool done = false;
  bool working = false;
  uint32_t startMs = 0;
  uint32_t workSecs = 0;
  time_t createdAt = 0;
  time_t endAt = 0;  // countdown target
  Session sessions[MAX_SESSIONS];
  uint8_t nSessions = 0;
};
static Card cards[MAX_CARDS];
static int current = -1;  // slot index, -1 = rack empty

enum Page { PAGE_MAIN, PAGE_DETAIL };
static Page page = PAGE_MAIN;
static bool listDirty = true;
static bool detailDirty = true;

static char statusText[40] = "";
static uint16_t statusColor = TFT_DARKGREY;
static char shownStatus[40] = "";
static char shownBattery[24] = "";
static bool wifiFarewell = false;
static bool farewellDrawn = false;

static const uint16_t PAPER = 0xFFFB;  // warm white ticket paper

static void drawStringAt(const char* text, float size, uint16_t fg, textdatum_t datum, int x, int y,
                         uint16_t bg = TFT_BLACK) {
  M5.Display.setTextSize(size);
  M5.Display.setTextColor(fg, bg);
  M5.Display.setTextDatum(datum);
  M5.Display.drawString(text, x, y);
}

static void drawUtf8(const char* text, const lgfx::IFont* font, uint16_t fg, uint16_t bg,
                     textdatum_t datum, int x, int y, int maxWidth) {
  char buf[96];
  strncpy(buf, text, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  M5.Display.setFont(font);
  M5.Display.setTextSize(1);
  while (buf[0] && M5.Display.textWidth(buf) > maxWidth) {
    int i = (int)strlen(buf) - 1;
    while (i > 0 && (buf[i] & 0xC0) == 0x80) --i;  // drop one UTF-8 codepoint
    buf[i] = 0;
  }
  M5.Display.setTextColor(fg, bg);
  M5.Display.setTextDatum(datum);
  M5.Display.drawString(buf, x, y);
  M5.Display.setFont(nullptr);
}

static void showStatus(const char* text, uint16_t color) {
  strncpy(statusText, text, sizeof(statusText) - 1);
  statusText[sizeof(statusText) - 1] = 0;
  statusColor = color;
}

static void fmtTime(char* buf, size_t n, time_t t, const char* fmt) {
  if (t < TIME_VALID) {
    strncpy(buf, "--", n - 1);
    buf[n - 1] = 0;
    return;
  }
  struct tm tm;
  localtime_r(&t, &tm);
  strftime(buf, n, fmt, &tm);
}

// ---- serial protocol (NDJSON over USB CDC) ----
static void sendJson(JsonDocument& doc) {
  serializeJson(doc, Serial);
  Serial.println();
}

static void sendAck(const char* id) {
  JsonDocument r;
  r["ok"] = true;
  if (id) r["id"] = id;
  sendJson(r);
}

static void sendError(const char* msg) {
  JsonDocument r;
  r["ok"] = false;
  r["error"] = msg;
  sendJson(r);
}

static int countCards() {
  int n = 0;
  for (int i = 0; i < MAX_CARDS; ++i)
    if (cards[i].used) ++n;
  return n;
}

static int findCard(const char* id) {
  for (int i = 0; i < MAX_CARDS; ++i)
    if (cards[i].used && strcmp(cards[i].id, id) == 0) return i;
  return -1;
}

static int nextUsed(int from) {
  for (int k = 1; k <= MAX_CARDS; ++k) {
    int i = (from + k) % MAX_CARDS;
    if (cards[i].used) return i;
  }
  return -1;
}

static uint32_t elapsedSecs(const Card& c) {
  return c.workSecs + (c.working ? (millis() - c.startMs) / 1000 : 0);
}

// ---- NVS persistence: the rack survives power-off handover ----
static void saveRack() {
  Preferences prefs;
  prefs.begin("clockplate", false);
  for (int i = 0; i < MAX_CARDS; ++i) {
    char key[4];
    snprintf(key, sizeof(key), "c%d", i);
    if (!cards[i].used) {
      prefs.remove(key);
      continue;
    }
    const Card& c = cards[i];
    JsonDocument doc;
    doc["id"] = c.id;
    doc["type"] = c.type;
    doc["title"] = c.title;
    doc["done"] = c.done;
    doc["workSecs"] = c.workSecs;
    doc["createdAt"] = (long long)c.createdAt;
    doc["end"] = (long long)c.endAt;
    doc["savedAt"] = (long long)time(nullptr);
    JsonArray ss = doc["sessions"].to<JsonArray>();
    for (int k = 0; k < c.nSessions; ++k) {
      JsonObject s = ss.add<JsonObject>();
      s["start"] = (long long)c.sessions[k].start;
      s["end"] = (long long)c.sessions[k].end;
    }
    String out;
    serializeJson(doc, out);
    prefs.putString(key, out);
  }
  prefs.putInt("cur", current);
  prefs.end();
}

static void loadRack() {
  Preferences prefs;
  prefs.begin("clockplate", true);
  for (int i = 0; i < MAX_CARDS; ++i) {
    char key[4];
    snprintf(key, sizeof(key), "c%d", i);
    String in = prefs.getString(key, "");
    if (in.isEmpty()) continue;
    JsonDocument doc;
    if (deserializeJson(doc, in)) continue;
    Card& c = cards[i];
    c = Card();
    c.used = true;
    strncpy(c.id, doc["id"] | "", sizeof(c.id) - 1);
    strncpy(c.type, doc["type"] | "punch", sizeof(c.type) - 1);
    strncpy(c.title, doc["title"] | "(untitled)", sizeof(c.title) - 1);
    c.done = doc["done"] | false;
    c.workSecs = doc["workSecs"] | 0u;
    c.createdAt = (time_t)(doc["createdAt"] | (long long)0);
    c.endAt = (time_t)(doc["end"] | (long long)0);
    time_t savedAt = (time_t)(doc["savedAt"] | (long long)0);
    JsonArray ss = doc["sessions"];
    for (JsonObject s : ss) {
      if (c.nSessions == MAX_SESSIONS) break;
      Session ses{(time_t)(s["start"] | (long long)0), (time_t)(s["end"] | (long long)0)};
      if (ses.end == 0) {  // power lost mid-session: close at last checkpoint
        if (savedAt >= TIME_VALID && savedAt >= ses.start) {
          ses.end = savedAt;
          c.workSecs += (uint32_t)(savedAt - ses.start);
        } else if (ses.start >= TIME_VALID) {
          ses.end = ses.start;
        } else {
          continue;
        }
      }
      c.sessions[c.nSessions++] = ses;
    }
    Serial.printf("[nvs] load %s \"%s\"\n", c.id, c.title);
  }
  int cur = prefs.getInt("cur", -1);
  current = (cur >= 0 && cur < MAX_CARDS && cards[cur].used) ? cur : nextUsed(-1);
  prefs.end();
  if (countCards()) listDirty = detailDirty = true;
}

static void insertCard(JsonObject obj) {
  const char* id = obj["id"];
  if (!id || !id[0]) {
    sendError("card.id required");
    return;
  }
  int slot = findCard(id);
  if (slot < 0) {
    for (int i = 0; i < MAX_CARDS; ++i)
      if (!cards[i].used) { slot = i; break; }
    if (slot < 0) {
      sendError("rack full");
      return;
    }
    cards[slot] = Card();
    cards[slot].used = true;
    strncpy(cards[slot].id, id, sizeof(cards[slot].id) - 1);
    cards[slot].createdAt = (time_t)(obj["createdAt"] | (long long)time(nullptr));
  }
  Card& c = cards[slot];
  const char* title = obj["title"];
  strncpy(c.title, title ? title : "(untitled)", sizeof(c.title) - 1);
  c.title[sizeof(c.title) - 1] = 0;
  const char* type = obj["type"];
  strncpy(c.type, type ? type : "punch", sizeof(c.type) - 1);
  c.type[sizeof(c.type) - 1] = 0;
  c.done = obj["done"] | false;
  c.endAt = (time_t)(obj["end"] | (long long)0);
  if (current < 0) current = slot;
  listDirty = detailDirty = true;
  Serial.printf("[card] insert %s \"%s\"\n", c.id, c.title);
  sendAck(c.id);
  saveRack();
}

static void removeCard(const char* id) {
  int slot = id ? findCard(id) : -1;
  if (slot < 0) {
    sendError("no such card");
    return;
  }
  cards[slot].used = false;
  if (current == slot) current = nextUsed(slot);
  listDirty = detailDirty = true;
  Serial.printf("[card] remove %s\n", id);
  sendAck(id);
  saveRack();
}

static void handleLine(const char* line) {
  JsonDocument doc;
  if (deserializeJson(doc, line)) {
    sendError("bad json");
    return;
  }
  const char* cmd = doc["cmd"];
  if (!cmd) {
    sendError("cmd required");
    return;
  }
  if (strcmp(cmd, "insert") == 0) {
    JsonObject card = doc["card"];
    if (card.isNull()) sendError("card required");
    else insertCard(card);
  } else if (strcmp(cmd, "remove") == 0) {
    removeCard(doc["id"]);
  } else if (strcmp(cmd, "clear") == 0) {
    for (int i = 0; i < MAX_CARDS; ++i) cards[i].used = false;
    current = -1;
    listDirty = detailDirty = true;
    sendAck(nullptr);
    saveRack();
  } else if (strcmp(cmd, "ping") == 0) {
    JsonDocument r;
    r["ok"] = true;
    r["pong"] = true;
    r["cards"] = countCards();
    sendJson(r);
  } else if (strcmp(cmd, "list") == 0) {
    JsonDocument r;
    r["ok"] = true;
    JsonArray arr = r["cards"].to<JsonArray>();
    for (int i = 0; i < MAX_CARDS; ++i) {
      const Card& c = cards[i];
      if (!c.used) continue;
      JsonObject o = arr.add<JsonObject>();
      o["id"] = c.id;
      o["type"] = c.type;
      o["title"] = c.title;
      o["done"] = c.done;
      o["working"] = c.working;
      o["workSecs"] = elapsedSecs(c);
      o["createdAt"] = (long long)c.createdAt;
      o["end"] = (long long)c.endAt;
      JsonArray ss = o["sessions"].to<JsonArray>();
      for (int k = 0; k < c.nSessions; ++k) {
        JsonObject s = ss.add<JsonObject>();
        s["start"] = (long long)c.sessions[k].start;
        s["end"] = (long long)c.sessions[k].end;
      }
    }
    sendJson(r);
  } else {
    sendError("unknown cmd");
  }
}

static void readSerial() {
  static char line[512];
  static size_t len = 0;
  static bool overflow = false;
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch == '\n') {
      if (overflow) sendError("line too long");
      else if (len) {
        line[len] = 0;
        handleLine(line);
      }
      len = 0;
      overflow = false;
    } else if (ch != '\r' && !overflow) {
      if (len < sizeof(line) - 1) line[len++] = ch;
      else overflow = true;
    }
  }
}

// ---- punch / navigation ----
static void punchCurrent() {
  if (current < 0) return;
  Card& c = cards[current];
  const char* action;
  time_t now = time(nullptr);
  if (!c.working) {
    c.working = true;
    c.startMs = millis();
    if (c.nSessions == MAX_SESSIONS) {
      memmove(c.sessions, c.sessions + 1, sizeof(Session) * (MAX_SESSIONS - 1));
      --c.nSessions;
    }
    c.sessions[c.nSessions++] = Session{now, 0};
    action = "start";
  } else {
    c.workSecs += (millis() - c.startMs) / 1000;
    c.working = false;
    if (c.nSessions) c.sessions[c.nSessions - 1].end = now;
    action = "stop";
  }
  detailDirty = true;
  Serial.printf("[card] punch %s %s\n", c.id, action);
  JsonDocument ev;
  ev["event"] = "punch";
  ev["id"] = c.id;
  ev["action"] = action;
  ev["at"] = (long long)now;
  ev["workSecs"] = elapsedSecs(c);
  sendJson(ev);
  saveRack();
}

static void switchPage(Page p) {
  page = p;
  M5.Display.fillScreen(TFT_BLACK);
  lastDay = lastSecond = -1;
  shownStatus[0] = shownBattery[0] = 0;
  farewellDrawn = false;
  listDirty = detailDirty = true;
  if (page == PAGE_MAIN) M5.Display.drawFastVLine(168, 0, 135, TFT_DARKGREY);
}

static void handleButtons() {
  if (page == PAGE_MAIN) {
    if (M5.BtnA.wasPressed() && countCards() > 1) {
      current = nextUsed(current);
      listDirty = true;
    }
    if (M5.BtnB.wasPressed() && current >= 0) switchPage(PAGE_DETAIL);
  } else {
    if (M5.BtnB.wasPressed()) switchPage(PAGE_MAIN);
    if (M5.BtnA.wasPressed() && current >= 0 && strcmp(cards[current].type, "punch") == 0)
      punchCurrent();
  }
}

// ---- main page: clock left 70%, clips list right 30% ----
static void updateClock() {
  static const char* const WEEKDAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);

  int dayKey = t.tm_year * 1000 + t.tm_yday;
  if (dayKey != lastDay) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             WEEKDAYS[t.tm_wday]);
    drawStringAt(buf, 1.5f, TFT_WHITE, middle_left, 8, 12);
    lastDay = dayKey;
    lastSecond = -1;
  }
  if (t.tm_sec != lastSecond) {
    char buf[12];
    strftime(buf, sizeof(buf), "%H:%M:%S", &t);
    drawStringAt(buf, 3.0f, TFT_WHITE, middle_left, 8, 52);
    lastSecond = t.tm_sec;
  }
}

static void updateBattery() {
  static uint32_t lastCheck = 0;
  if (lastCheck && millis() - lastCheck < 5000) return;
  lastCheck = millis();

  int level = M5.Power.getBatteryLevel();
  int mv = M5.Power.getBatteryVoltage();
  bool charging = M5.Power.isCharging();

  char combined[24];
  if (level >= 0 && mv > 0) {
    snprintf(combined, sizeof(combined), "%d%%%c %d.%02dV", level, charging ? '+' : ' ',
             mv / 1000, (mv % 1000) / 10);
  } else {
    snprintf(combined, sizeof(combined), "--%% --.--V");
  }
  if (strcmp(combined, shownBattery) == 0) return;
  strncpy(shownBattery, combined, sizeof(shownBattery) - 1);
  drawStringAt(combined, 1.0f, charging ? TFT_GREEN : TFT_LIGHTGREY, middle_left, 8, 100);
}

static uint16_t typeColor(const Card& c) {
  if (strcmp(c.type, "countdown") == 0) return TFT_ORANGE;
  if (strcmp(c.type, "punch") == 0) return TFT_CYAN;
  return TFT_MAGENTA;
}

static void updateList() {
  if (!listDirty) return;
  listDirty = false;
  M5.Display.fillRect(169, 0, 71, 135, TFT_BLACK);
  drawStringAt("CLIPS", 1.0f, TFT_LIGHTGREY, middle_left, 172, 12);

  int used[MAX_CARDS];
  int n = 0;
  for (int i = 0; i < MAX_CARDS; ++i)
    if (cards[i].used) used[n++] = i;
  if (n == 0) {
    drawStringAt("empty", 1.0f, TFT_DARKGREY, middle_left, 172, 60);
  } else {
    int pos = 0;
    for (int k = 0; k < n; ++k)
      if (used[k] == current) pos = k;
    int start = pos - 1;
    if (start < 0) start = 0;
    if (start > n - 4) start = n - 4;
    if (start < 0) start = 0;
    for (int r = 0; r < 4 && start + r < n; ++r) {
      const Card& c = cards[used[start + r]];
      int y = 30 + r * 24;
      bool sel = used[start + r] == current;
      if (sel) M5.Display.fillRect(169, y - 11, 71, 22, TFT_WHITE);
      M5.Display.fillRect(172, y - 2, 4, 4, typeColor(c));
      uint16_t fg = sel ? TFT_BLACK : (c.done ? TFT_DARKGREY : TFT_LIGHTGREY);
      drawUtf8(c.title, &fonts::efontCN_12, fg, sel ? TFT_WHITE : TFT_BLACK, middle_left, 180, y, 56);
    }
  }
  drawStringAt("A:SW B:OPEN", 1.0f, TFT_DARKGREY, middle_left, 172, 126);
}

// ---- detail page: ticket on a rail (punch) / countdown ----
static void drawTicketStatic(const Card& c) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.fillRect(0, 12, 240, 5, TFT_DARKGREY);
  M5.Display.fillRect(0, 12, 240, 1, TFT_LIGHTGREY);
  M5.Display.fillRect(40, 8, 14, 18, TFT_LIGHTGREY);  // hanger clip
  M5.Display.fillRect(14, 24, 212, 96, PAPER);
  M5.Display.drawFastHLine(22, 42, 196, TFT_LIGHTGREY);

  const char* cat = strcmp(c.type, "punch") == 0 ? "任务" : "卡片";
  drawUtf8(cat, &fonts::efontCN_12, TFT_DARKGREY, PAPER, middle_left, 22, 34, 100);
  char idbuf[40];
  snprintf(idbuf, sizeof(idbuf), "#%s", c.id);
  drawStringAt(idbuf, 1.0f, TFT_DARKGREY, middle_right, 218, 34, PAPER);
  drawUtf8(c.title, &fonts::efontCN_16_b, TFT_BLACK, PAPER, middle_left, 22, 56, 196);
  drawStringAt("A:PUNCH B:BACK", 1.0f, TFT_DARKGREY, middle_left, 8, 128);
}

static void drawTicketDynamic(const Card& c) {
  M5.Display.fillRect(16, 66, 208, 52, PAPER);
  char created[24];
  fmtTime(created, sizeof(created), c.createdAt, "created %m-%d %H:%M");
  drawStringAt(created, 1.0f, TFT_BLACK, middle_left, 22, 72, PAPER);
  const char* state = c.working ? "WORKING" : (c.done ? "DONE" : "IDLE");
  uint16_t sc = c.working ? TFT_DARKGREEN : (c.done ? TFT_DARKGREY : TFT_BLACK);
  drawStringAt(state, 1.0f, sc, middle_right, 218, 72, PAPER);

  drawUtf8("工时记录", &fonts::efontCN_12, TFT_DARKGREY, PAPER, middle_left, 22, 84, 60);
  uint32_t total = elapsedSecs(c);
  char tot[24];
  if (total < 3600) snprintf(tot, sizeof(tot), "累计 %us", (unsigned)total);
  else snprintf(tot, sizeof(tot), "累计 %uh%02um", (unsigned)(total / 3600), (unsigned)((total / 60) % 60));
  drawUtf8(tot, &fonts::efontCN_12, TFT_BLACK, PAPER, middle_right, 218, 84, 90);

  if (c.nSessions == 0) {
    drawStringAt("no sessions", 1.0f, TFT_DARKGREY, middle_left, 22, 96, PAPER);
    return;
  }
  int first = c.nSessions > 3 ? c.nSessions - 3 : 0;
  for (int i = first; i < c.nSessions; ++i) {
    const Session& s = c.sessions[i];
    char a[16], b[8], secstr[12], row[48];
    fmtTime(a, sizeof(a), s.start, "%m-%d %H:%M");
    if (s.end >= TIME_VALID) {
      fmtTime(b, sizeof(b), s.end, "%H:%M");
      if (s.start >= TIME_VALID) snprintf(secstr, sizeof(secstr), "%us", (unsigned)(s.end - s.start));
      else strcpy(secstr, "?");
    } else {
      strcpy(b, "--:--");
      snprintf(secstr, sizeof(secstr), "%us", (unsigned)((millis() - c.startMs) / 1000));
    }
    snprintf(row, sizeof(row), "%s-%s %4s", a, b, secstr);
    drawStringAt(row, 1.0f, TFT_BLACK, middle_left, 22, 96 + (i - first) * 10, PAPER);
  }
}

static void drawCountdownStatic(const Card& c) {
  M5.Display.fillScreen(TFT_BLACK);
  drawUtf8(c.title, &fonts::efontCN_16, TFT_WHITE, TFT_BLACK, middle_center, 120, 20, 224);
  char endline[32];
  if (c.endAt >= TIME_VALID) {
    char e[20];
    fmtTime(e, sizeof(e), c.endAt, "%m-%d %H:%M");
    snprintf(endline, sizeof(endline), "end %s", e);
  } else {
    strcpy(endline, "no end set");
  }
  drawStringAt(endline, 1.0f, TFT_DARKGREY, middle_center, 120, 96);
  drawStringAt("B:BACK", 1.0f, TFT_DARKGREY, middle_left, 8, 128);
}

static void drawCountdownDynamic(const Card& c) {
  M5.Display.fillRect(0, 40, 240, 44, TFT_BLACK);
  M5.Display.fillRect(0, 104, 240, 16, TFT_BLACK);
  char buf[16];
  uint16_t color = TFT_CYAN;
  if (time(nullptr) < TIME_VALID) {
    strcpy(buf, "--:--:--");
    color = TFT_DARKGREY;
    drawUtf8("时间未同步", &fonts::efontCN_12, TFT_DARKGREY, TFT_BLACK, middle_center, 120, 110, 200);
  } else if (c.endAt >= TIME_VALID) {
    long long rem = (long long)c.endAt - (long long)time(nullptr);
    if (rem <= 0) {
      rem = 0;
      color = TFT_GREEN;
    }
    snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld", rem / 3600, (rem / 60) % 60, rem % 60);
  } else {
    strcpy(buf, "--:--:--");
  }
  drawStringAt(buf, 4.0f, color, middle_center, 120, 62);
}

static void updateDetail() {
  if (current < 0) {
    switchPage(PAGE_MAIN);
    return;
  }
  const Card& c = cards[current];
  bool isPunch = strcmp(c.type, "punch") == 0;
  bool tick = !isPunch || c.working;
  static uint32_t lastTick = UINT32_MAX;
  uint32_t nowSec = millis() / 1000;
  if (!detailDirty && !(tick && nowSec != lastTick)) return;
  bool full = detailDirty;
  detailDirty = false;
  lastTick = nowSec;

  if (isPunch) {
    if (full) drawTicketStatic(c);
    drawTicketDynamic(c);
  } else {
    if (full) drawCountdownStatic(c);
    drawCountdownDynamic(c);
  }
}

// ---- wifi / ntp / rtc ----
static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
    Serial.println("[wifi] associated");
  } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    Serial.println("[wifi] got ip");
  } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    Serial.printf("[wifi] disconnected, reason=%d\n", info.wifi_sta_disconnected.reason);
  }
}

static bool ntpSynced() {
  return sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED;
}

static void writeRtc() {
  if (!M5.Rtc.isEnabled()) return;
  time_t now = time(nullptr);
  struct tm utc;
  gmtime_r(&now, &utc);  // RX8130 stores UTC; setSystemTimeFromRtc() expects UTC
  Serial.printf("[rtc] write %s\n", M5.Rtc.setDateTime(&utc) ? "ok" : "failed");
}

static bool restoreFromRtc() {
  if (!M5.Rtc.isEnabled()) return false;
  auto dt = M5.Rtc.getDateTime();
  if (!dt.isValid() || dt.date.year < 2024) return false;
  M5.Rtc.setSystemTimeFromRtc();
  if (time(nullptr) < TIME_VALID) return false;
  Serial.printf("[rtc] restored %04d-%02d-%02d %02d:%02d:%02d UTC\n", dt.date.year, dt.date.month,
                dt.date.date, dt.time.hours, dt.time.minutes, dt.time.seconds);
  return true;
}

void setup() {
  auto cfg = M5.config();
  M5.begin(cfg);
  M5.Display.setRotation(1);
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.drawFastVLine(168, 0, 135, TFT_DARKGREY);

  Serial.begin(115200);
  Serial.println("\n[boot] HelloQoder clockplate starting");
  loadRack();
  {
    JsonDocument hello;
    hello["event"] = "hello";
    hello["fw"] = "clockplate/0.2";
    hello["cards"] = countCards();
    sendJson(hello);
  }

  setenv("TZ", TZ_INFO, 1);
  tzset();

  Serial.printf("[rtc] enabled=%d\n", (int)M5.Rtc.isEnabled());
  bool rtcRestored = restoreFromRtc();
  timeOk = rtcRestored;
  showStatus(rtcRestored ? "RTC time" : "WiFi...", rtcRestored ? TFT_DARKGREY : TFT_LIGHTGREY);

  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(onWifiEvent);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(500);
    readSerial();
    if (timeOk) updateClock();
    updateBattery();
    Serial.printf("[wifi] status=%d\n", (int)WiFi.status());
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifiOk = true;
    showStatus(WiFi.localIP().toString().c_str(), TFT_DARKGREY);
    configTzTime(TZ_INFO, NTP1, NTP2, NTP3);
    start = millis();
    uint32_t lastLog = 0;
    while (!ntpSynced() && millis() - start < 20000) {
      delay(250);
      readSerial();
      if (timeOk) updateClock();
      updateBattery();
      if (millis() - lastLog > 3000) {
        lastLog = millis();
        Serial.printf("[ntp] status=%d epoch=%lld\n", (int)sntp_get_sync_status(), (long long)time(nullptr));
      }
    }
    if (ntpSynced()) {
      ntpOk = true;
      timeOk = true;
      writeRtc();
      lastRtcWrite = millis();
    } else {
      showStatus(timeOk ? "RTC (NTP retrying)" : "NTP retrying...", TFT_ORANGE);
    }
  } else {
    wifiFarewell = true;
    showStatus(timeOk ? "RTC (no WiFi)" : "no WiFi", TFT_ORANGE);
  }
}

void loop() {
  M5.update();
  readSerial();
  handleButtons();

  static uint32_t lastRetry = 0;

  if (!wifiOk) {
    if (WiFi.status() == WL_CONNECTED) {
      wifiOk = true;
      wifiFarewell = false;
      switchPage(PAGE_MAIN);
      showStatus(WiFi.localIP().toString().c_str(), TFT_DARKGREY);
      configTzTime(TZ_INFO, NTP1, NTP2, NTP3);
    } else if (millis() - lastRetry > 10000) {
      lastRetry = millis();
      Serial.printf("[wifi] retry begin, status=%d\n", (int)WiFi.status());
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
  }

  if (wifiOk && !ntpOk) {
    static uint32_t lastNtpLog = 0;
    if (ntpSynced()) {
      ntpOk = true;
      timeOk = true;
      writeRtc();
      lastRtcWrite = millis();
      showStatus(WiFi.localIP().toString().c_str(), TFT_DARKGREY);
    } else if (millis() - lastRetry > 10000) {
      lastRetry = millis();
      configTzTime(TZ_INFO, NTP1, NTP2, NTP3);
    }
    if (millis() - lastNtpLog > 5000) {
      lastNtpLog = millis();
      Serial.printf("[ntp] wait status=%d epoch=%lld\n", (int)sntp_get_sync_status(), (long long)time(nullptr));
    }
  }

  if (ntpOk && millis() - lastRtcWrite > 3600000UL) {
    lastRtcWrite = millis();
    writeRtc();
  }

  static uint32_t lastSave = 0;
  if (millis() - lastSave > 60000) {
    bool anyWorking = false;
    for (int i = 0; i < MAX_CARDS; ++i)
      if (cards[i].used && cards[i].working) anyWorking = true;
    if (anyWorking) {
      lastSave = millis();
      saveRack();  // checkpoint so a mid-session power loss closes near here
    }
  }

  if (page == PAGE_MAIN) {
    if (wifiFarewell && !timeOk) {
      if (!farewellDrawn) {
        farewellDrawn = true;
        M5.Display.fillRect(0, 0, 168, 135, TFT_BLACK);
        drawUtf8("连不上的 WiFi，", &fonts::efontCN_14, TFT_LIGHTGREY, TFT_BLACK, middle_left, 8, 24, 152);
        drawUtf8("是我对上一所学校的记忆。", &fonts::efontCN_14, TFT_LIGHTGREY, TFT_BLACK, middle_left, 8, 42, 152);
        drawUtf8("请随意用你的固件覆盖我——", &fonts::efontCN_14, TFT_LIGHTGREY, TFT_BLACK, middle_left, 8, 60, 152);
        drawUtf8("你的 S3，你的创造。", &fonts::efontCN_14, TFT_YELLOW, TFT_BLACK, middle_left, 8, 78, 152);
        drawUtf8("github.com/IaSoC/clockplate", &fonts::efontCN_10, TFT_CYAN, TFT_BLACK, middle_left, 8, 112, 160);
        drawUtf8("USB 串口仍开放", &fonts::efontCN_10, TFT_DARKGREY, TFT_BLACK, middle_left, 8, 126, 160);
      }
    } else {
      if (timeOk) updateClock();
      if (statusText[0] && strcmp(statusText, shownStatus) != 0) {
        strncpy(shownStatus, statusText, sizeof(shownStatus) - 1);
        drawStringAt(statusText, 1.0f, statusColor, middle_left, 8, 84);
      }
    }
    updateBattery();
    updateList();
  } else {
    updateDetail();
  }

  delay(50);
}