// deej-encoder-oled: WiFi volume controller for deej
// requires the arduinoWebSockets library (Links2004) from Library Manager

#include <U8g2lib.h>
#include <Wire.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <WebSocketsClient.h>
#include <FS.h>
#include <time.h>
#include "icons.h"
#include "webui.h"

// ── Pin Definitions ──────────────────────────────────────────────
#define ENCODER_A     D5   // GPIO14 - CLK
#define ENCODER_B     D6   // GPIO12 - DT
#define ENCODER_PUSH  D7   // GPIO13 - SW

// ── Display ───────────────────────────────────────────────────────
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

// ── WiFi Configuration ────────────────────────────────────────────
const char* WIFI_SSID = "Pingeling-2.4";
const char* WIFI_PASS = "ktYAf66382";
const char* AP_SSID  = "deej-controller";
const char* AP_PASS  = "deej1234";
IPAddress apIP(192, 168, 4, 1);

// runtime network settings, overridable via the web UI (persisted in /settings.txt).
// the hardcoded values above act as defaults until the first save
String wifiSsid = WIFI_SSID;
String wifiPass = WIFI_PASS;
String deejIp   = "auto";  // "auto" = discover deej via mDNS, otherwise a fixed IP
int    deejPort = 4729;

// set when the web UI changes network settings; the loop applies it without blocking
bool wifiReconnectPending = false;
unsigned long wifiReconnectStart = 0;

// ── Channel Storage ───────────────────────────────────────────────
#define MAX_CHANNELS  12
#define MAX_NAME_LEN  24
#define VOLUME_STEP   2

struct Channel {
  char name[MAX_NAME_LEN + 1];
  uint8_t icon;
};

Channel channels[MAX_CHANNELS];
int    channelCount = 6;
int    volumes[MAX_CHANNELS];

// volume persistence: saves are throttled to avoid flash wear
bool volumesDirty = false;
unsigned long lastVolumeSave = 0;
const unsigned long VOLUME_SAVE_INTERVAL = 5000;

// ── Default Channels ──────────────────────────────────────────────
const Channel DEFAULT_CHANNELS[] = {
  {"Master",   0},
  {"Music",    4},
  {"Browser",  3},
  {"Mic",      5},
  {"Discord",  2},
  {"Games",    1}
};
const int DEFAULT_COUNT = 6;

// ── UI State ──────────────────────────────────────────────────────
enum Mode { NAVIGATE, ADJUST, CLOCK, SCREENSAVER };
Mode  mode          = NAVIGATE;
int   selectedIndex = 0;
bool  displayDirty  = true;

// ── Screensaver ────────────────────────────────────────────────────
unsigned long lastActivity = 0;
const unsigned long SAVER_IDLE_MS  = 20000;
Mode savedMode = NAVIGATE;
int saverMode = 0;  // 0=eyes, 1=dim
bool displayOff = false;

// Animated eyes state
struct EyeData {
  int x, y, w, h;
};
EyeData leftEye, rightEye;
int eyeRadius = 10;

const int REF_EYE_W = 40, REF_EYE_H = 40;
const int REF_EYE_GAP = 10;
const int REF_EYE_R = 10;

int saverAnimIdx = 0;
unsigned long saverStepTime = 0;
int saverSubStep = 0;
const int SAVER_FPS = 30;

void resetEyes(bool draw = true) {
  leftEye.w = REF_EYE_W;
  leftEye.h = REF_EYE_H;
  rightEye.w = REF_EYE_W;
  rightEye.h = REF_EYE_H;
  leftEye.x = 64 - REF_EYE_W / 2 - REF_EYE_GAP / 2;
  leftEye.y = 32;
  rightEye.x = 64 + REF_EYE_W / 2 + REF_EYE_GAP / 2;
  rightEye.y = 32;
  eyeRadius = REF_EYE_R;
  if (draw) drawDisplay();
}

void drawEyesFrame() {
  u8g2.clearBuffer();
  u8g2.setContrast(0);

  int rl = min(eyeRadius, min(leftEye.w, leftEye.h) / 2);
  u8g2.setDrawColor(1);
  u8g2.drawRBox(leftEye.x - leftEye.w / 2, leftEye.y - leftEye.h / 2, leftEye.w, leftEye.h, rl);

  int rr = min(eyeRadius, min(rightEye.w, rightEye.h) / 2);
  u8g2.drawRBox(rightEye.x - rightEye.w / 2, rightEye.y - rightEye.h / 2, rightEye.w, rightEye.h, rr);

  u8g2.sendBuffer();
}

// delay with input check — returns true if interrupted
bool saverDelay(int ms) {
  for (int d = 0; d < ms; d++) {
    delay(1);
    if (digitalRead(ENCODER_A) == LOW || digitalRead(ENCODER_PUSH) == LOW) return true;
  }
  return false;
}

void eyeBlink(int speed = 12) {
  resetEyes(false);
  for (int i = 0; i < 3; i++) {
    leftEye.h -= speed; rightEye.h -= speed;
    leftEye.w += 3; rightEye.w += 3;
    eyeRadius = min(REF_EYE_R, leftEye.h / 2);
    drawEyesFrame(); if(saverDelay(50))return;
  }
  for (int i = 0; i < 3; i++) {
    leftEye.h += speed; rightEye.h += speed;
    leftEye.w -= 3; rightEye.w -= 3;
    eyeRadius = min(REF_EYE_R, leftEye.h / 2);
    drawEyesFrame(); if(saverDelay(50))return;
  }
  resetEyes();
}

void eyeSleep() {
  leftEye.h = 4; rightEye.h = 4;
  leftEye.w = REF_EYE_W; rightEye.w = REF_EYE_W;
  leftEye.x = 64 - REF_EYE_W / 2 - REF_EYE_GAP / 2;
  leftEye.y = 32;
  rightEye.x = 64 + REF_EYE_W / 2 + REF_EYE_GAP / 2;
  rightEye.y = 32;
  eyeRadius = 0;
  drawEyesFrame();
}

void eyeWakeup() {
  resetEyes(false);
  for (int h = 4; h <= REF_EYE_H; h += 3) {
    leftEye.h = h; rightEye.h = h;
    eyeRadius = min(REF_EYE_R, h / 2);
    drawEyesFrame(); if(saverDelay(25))return;
  }
  resetEyes();
}

void eyeHappy() {
  resetEyes();
  int off = REF_EYE_H / 2;
  for (int i = 0; i < 10; i++) {
    u8g2.setDrawColor(0);
    u8g2.drawBox(leftEye.x - leftEye.w / 2, leftEye.y + off, leftEye.w, leftEye.h);
    u8g2.drawBox(rightEye.x - rightEye.w / 2, rightEye.y + off, rightEye.w, rightEye.h);
    off -= 2;
    u8g2.sendBuffer(); if(saverDelay(40))return;
  }
  if (saverDelay(1000)) return;
  resetEyes();
}

void eyeSaccade(int dx, int dy) {
  for (int i = 1; i <= 2; i++) {
    leftEye.x += 8 * dx; rightEye.x += 8 * dx;
    leftEye.y += 6 * dy; rightEye.y += 6 * dy;
    int ch = (i == 1) ? -8 : 8;
    leftEye.h += ch; rightEye.h += ch;
    drawEyesFrame(); if(saverDelay(40))return;
  }
}

void eyeMoveBig(int dir) {
  resetEyes(false);
  for (int i = 0; i < 3; i++) {
    leftEye.x += 2 * dir; rightEye.x += 2 * dir;
    leftEye.h -= 5; rightEye.h -= 5;
    EyeData* t = (dir > 0) ? &rightEye : &leftEye;
    t->h += 1; t->w += 1;
    drawEyesFrame(); if(saverDelay(50))return;
  }
  for (int i = 0; i < 3; i++) {
    leftEye.x += 2 * dir; rightEye.x += 2 * dir;
    leftEye.h += 5; rightEye.h += 5;
    EyeData* t = (dir > 0) ? &rightEye : &leftEye;
    t->h += 1; t->w += 1;
    drawEyesFrame(); if(saverDelay(50))return;
  }
  delay(1000);
  for (int i = 0; i < 3; i++) {
    leftEye.x -= 2 * dir; rightEye.x -= 2 * dir;
    leftEye.h -= 5; rightEye.h -= 5;
    EyeData* t = (dir > 0) ? &rightEye : &leftEye;
    t->h -= 1; t->w -= 1;
    drawEyesFrame(); if(saverDelay(50))return;
  }
  for (int i = 0; i < 3; i++) {
    leftEye.x -= 2 * dir; rightEye.x -= 2 * dir;
    leftEye.h += 5; rightEye.h += 5;
    EyeData* t = (dir > 0) ? &rightEye : &leftEye;
    t->h -= 1; t->w -= 1;
    drawEyesFrame(); if(saverDelay(50))return;
  }
  resetEyes();
}

void eyeSaccadeRandom() {
  resetEyes();
  for (int i = 0; i < 20; i++) {
    int dx = random(-1, 2), dy = random(-1, 2);
    eyeSaccade(dx, dy);
    delay(10);
    eyeSaccade(-dx, -dy);
    delay(10);
  }
  resetEyes();
}

void runSaverAnimation() {
  static int idx = 0;
  unsigned long now = millis();
  if (now - saverStepTime < 50) return;
  saverStepTime = now;

  switch (idx) {
    case 0: eyeSleep(); break;
    case 1: eyeWakeup(); break;
    case 2: resetEyes(); break;
    case 3: eyeMoveBig(1); break;
    case 4: eyeMoveBig(-1); break;
    case 5: eyeBlink(12); break;
    case 6: eyeBlink(12); if (saverDelay(1000)) return; break;
    case 7: eyeHappy(); break;
  }

  idx++;
  if (idx > 7) idx = 0;
  resetEyes();
}

// ── Encoder State ─────────────────────────────────────────────────
volatile int    encoderPos     = 0;
volatile uint8_t encLastState  = 0;
int             lastEncoderPos = 0;
bool          buttonPressed  = false;
unsigned long lastButtonTime = 0;
unsigned long buttonDownStart = 0;
const unsigned long BUTTON_DEBOUNCE   = 200;
const unsigned long LONG_PRESS_MS    = 800;
const unsigned long CLOCK_TIMEOUT_MS = 10000;

// ── Web Server ────────────────────────────────────────────────────
ESP8266WebServer server(80);
bool wifiConnected = false;

// ── deej websocket link ───────────────────────────────────────────
WebSocketsClient webSocket;
bool deejConnected = false;
bool deejDiscoveryDone = false;
unsigned long lastDiscoveryAttempt = 0;

// ── Timing ────────────────────────────────────────────────────────
unsigned long lastSerialSend = 0;

// ═══════════════════════════════════════════════════════════════════
//  SPIFFS: Load / Save Channels
// ═══════════════════════════════════════════════════════════════════

void loadChannels() {
  // default everything to 20% - stored volumes below (if any) override this
  for (int i = 0; i < MAX_CHANNELS; i++) volumes[i] = 20;

  File f = SPIFFS.open("/channels.txt", "r");
  if (!f) {
    for (int i = 0; i < DEFAULT_COUNT; i++) {
      channels[i] = DEFAULT_CHANNELS[i];
    }
    channelCount = DEFAULT_COUNT;
    return;
  }

  channelCount = 0;
  while (f.available() && channelCount < MAX_CHANNELS) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    int sep = line.indexOf('|');
    if (sep > 0 && sep < MAX_NAME_LEN) {
      strncpy(channels[channelCount].name, line.substring(0, sep).c_str(), MAX_NAME_LEN);
      channels[channelCount].name[MAX_NAME_LEN] = 0;

      // optional third field: last volume (legacy two-field lines default to 20)
      String rest = line.substring(sep + 1);
      int sep2 = rest.indexOf('|');
      if (sep2 >= 0) {
        channels[channelCount].icon = rest.substring(0, sep2).toInt();
        volumes[channelCount] = constrain(rest.substring(sep2 + 1).toInt(), 0, 100);
      } else {
        channels[channelCount].icon = rest.toInt();
      }
      channelCount++;
    }
  }
  f.close();

  if (channelCount == 0) {
    for (int i = 0; i < DEFAULT_COUNT; i++) channels[i] = DEFAULT_CHANNELS[i];
    channelCount = DEFAULT_COUNT;
  }
  yield();
}

void saveChannels() {
  File f = SPIFFS.open("/channels.txt", "w");
  if (!f) return;

  for (int i = 0; i < channelCount; i++) {
    f.print(channels[i].name);
    f.print("|");
    f.print(channels[i].icon);
    f.print("|");
    f.println(volumes[i]);
  }
  f.close();

  volumesDirty = false;
  lastVolumeSave = millis();
  yield();
}

// ═══════════════════════════════════════════════════════════════════
//  WiFi Setup
// ═══════════════════════════════════════════════════════════════════

void setupWiFi() {
  WiFi.mode(WIFI_AP_STA);

  bool trySTA = (wifiSsid.length() > 0 && wifiSsid != "your_wifi_ssid");

  if (trySTA) {
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
      delay(500);
    }
    wifiConnected = (WiFi.status() == WL_CONNECTED);
  }

  if (!wifiConnected) {
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    WiFi.softAP(AP_SSID, AP_PASS);
  }

  Serial.print("WiFi: ");
  if (wifiConnected) {
    Serial.print("STA ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.print("AP  ");
    Serial.println(AP_SSID);
  }
}

void syncTime() {
  if (!wifiConnected) return;

  // let network stack settle
  delay(1000);

  configTzTime("CET-1CEST,M3.5.0/2,M10.5.0/3", "pool.ntp.org", "time.nist.gov");

  time_t now = time(nullptr);
  int attempts = 0;
  while (now < 1000000000 && attempts < 40) {
    delay(250);
    now = time(nullptr);
    attempts++;
  }

  if (now < 1000000000) {
    // retry once
    configTzTime("CET-1CEST,M3.5.0/2,M10.5.0/3", "pool.ntp.org");
    attempts = 0;
    while (now < 1000000000 && attempts < 40) {
      delay(250);
      now = time(nullptr);
      attempts++;
    }
  }

  Serial.print("NTP: ");
  if (now > 1000000000) {
    Serial.println(ctime(&now));
  } else {
    Serial.println("FAILED");
  }
}

// ═══════════════════════════════════════════════════════════════════
//  JSON Helpers (minimal, no library dependency)
// ═══════════════════════════════════════════════════════════════════

String jsonString(const String& json, const String& key) {
  String pat = "\"" + key + "\":\"";
  int s = json.indexOf(pat);
  if (s < 0) return "";
  s += pat.length();
  int e = json.indexOf("\"", s);
  if (e < 0) return "";
  return json.substring(s, e);
}

int jsonInt(const String& json, const String& key) {
  String pat = "\"" + key + "\":";
  int s = json.indexOf(pat);
  if (s < 0) return 0;
  s += pat.length();
  int e = json.indexOf(",", s);
  if (e < 0) e = json.indexOf("}", s);
  if (e < 0) return 0;
  return json.substring(s, e).toInt();
}

void sendChannelsJson() {
  String json = "[";
  for (int i = 0; i < channelCount; i++) {
    if (i > 0) json += ",";
    json += "{\"name\":\"";
    json += channels[i].name;
    json += "\",\"volume\":";
    json += volumes[i];
    json += ",\"icon\":";
    json += channels[i].icon;
    json += "}";
  }
  json += "]";
  server.send(200, "application/json", json);
}

// ═══════════════════════════════════════════════════════════════════
//  Web Server Handlers
// ═══════════════════════════════════════════════════════════════════

void handleRoot() {
  server.send(200, "text/html", WEBUI_HTML);
}

void handleGetChannels() {
  sendChannelsJson();
}

void handleAddChannel() {
  if (!server.hasArg("plain")) { server.send(400); return; }
  String body = server.arg("plain");
  String name = jsonString(body, "name");
  int icon = jsonInt(body, "icon");

  if (name.length() == 0 || channelCount >= MAX_CHANNELS) {
    server.send(400);
    return;
  }

  strncpy(channels[channelCount].name, name.c_str(), MAX_NAME_LEN);
  channels[channelCount].name[MAX_NAME_LEN] = 0;
  channels[channelCount].icon = constrain(icon, 0, ICON_COUNT - 1);
  volumes[channelCount] = 50;
  channelCount++;
  saveChannels();

  if (selectedIndex > channelCount) selectedIndex = channelCount;
  displayDirty = true;

  server.send(200, "application/json", "{\"ok\":true}");
}

void handleDeleteChannel() {
  int idx = server.arg("index").toInt();
  if (idx < 0 || idx >= channelCount) { server.send(400); return; }

  for (int i = idx; i < channelCount - 1; i++) {
    channels[i] = channels[i + 1];
    volumes[i] = volumes[i + 1];
  }
  channelCount--;
  saveChannels();

  if (selectedIndex > channelCount) selectedIndex = channelCount;
  if (selectedIndex < 0) selectedIndex = 0;
  displayDirty = true;

  server.send(200, "application/json", "{\"ok\":true}");
}

void handleRenameChannel() {
  int idx = server.arg("index").toInt();
  if (idx < 0 || idx >= channelCount) { server.send(400); return; }

  if (server.hasArg("plain")) {
    String body = server.arg("plain");
    String name = jsonString(body, "name");
    int icon = jsonInt(body, "icon");

    if (name.length() > 0) {
      strncpy(channels[idx].name, name.c_str(), MAX_NAME_LEN);
      channels[idx].name[MAX_NAME_LEN] = 0;
    }

    // also support icon-only updates
    String iconPat = "\"icon\":";
    if (body.indexOf(iconPat) >= 0) {
      channels[idx].icon = constrain(jsonInt(body, "icon"), 0, ICON_COUNT - 1);
    }

    saveChannels();
    displayDirty = true;
  }

  server.send(200, "application/json", "{\"ok\":true}");
}

void handleReorder() {
  if (!server.hasArg("plain")) { server.send(400); return; }
  String body = server.arg("plain");
  int from = jsonInt(body, "from");
  int to   = jsonInt(body, "to");

  if (from < 0 || from >= channelCount || to < 0 || to >= channelCount || from == to) {
    server.send(400);
    return;
  }

  Channel tmpCh = channels[from];
  int tmpVol = volumes[from];

  if (from < to) {
    for (int i = from; i < to; i++) {
      channels[i] = channels[i + 1];
      volumes[i] = volumes[i + 1];
    }
  } else {
    for (int i = from; i > to; i--) {
      channels[i] = channels[i - 1];
      volumes[i] = volumes[i - 1];
    }
  }

  channels[to] = tmpCh;
  volumes[to] = tmpVol;

  // update selection to track the moved item
  if (selectedIndex == from) {
    selectedIndex = to;
  } else if (from < to && selectedIndex > from && selectedIndex <= to) {
    selectedIndex--;
  } else if (from > to && selectedIndex >= to && selectedIndex < from) {
    selectedIndex++;
  }

  saveChannels();
  displayDirty = true;
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleSetVolume() {
  if (!server.hasArg("plain")) { server.send(400); return; }
  String body = server.arg("plain");
  int idx = jsonInt(body, "index");
  int vol = jsonInt(body, "volume");

  if (idx < 0 || idx >= channelCount) { server.send(400); return; }

  volumes[idx] = constrain(vol, 0, 100);
  volumesDirty = true;
  displayDirty = true;

  server.send(200, "application/json", "{\"ok\":true}");
}

void saveSettings() {
  File f = SPIFFS.open("/settings.txt", "w");
  if (!f) return;
  f.println("saver=" + String(saverMode));
  f.println("wifi_ssid=" + wifiSsid);
  f.println("wifi_pass=" + wifiPass);
  f.println("deej_ip=" + deejIp);
  f.println("deej_port=" + String(deejPort));
  f.close();
  yield();
}

void handleSettings() {
  if (!server.hasArg("plain")) { server.send(400); return; }
  String body = server.arg("plain");

  bool credsChanged = false;
  bool deejAddressChanged = false;

  if (body.indexOf("\"saver\"") >= 0) {
    saverMode = constrain(jsonInt(body, "saver"), 0, 1);
  }

  if (body.indexOf("\"wifi_ssid\"") >= 0) {
    String ssid = jsonString(body, "wifi_ssid");
    ssid.trim();
    if (ssid.length() > 0 && ssid != wifiSsid) {
      wifiSsid = ssid;
      credsChanged = true;
    }
  }

  if (body.indexOf("\"wifi_pass\"") >= 0) {
    String pass = jsonString(body, "wifi_pass");
    if (pass != wifiPass) {
      wifiPass = pass;
      credsChanged = true;
    }
  }

  if (body.indexOf("\"deej_ip\"") >= 0) {
    String ip = jsonString(body, "deej_ip");
    ip.trim();
    if (ip != deejIp) {
      deejIp = ip;
      deejAddressChanged = true;
    }
  }

  if (body.indexOf("\"deej_port\"") >= 0) {
    int p = jsonInt(body, "deej_port");
    if (p > 0 && p < 65536 && p != deejPort) {
      deejPort = p;
      deejAddressChanged = true;
    }
  }

  saveSettings();

  // apply network changes: re-discover deej immediately, and reconnect wifi if
  // credentials changed (done in loop() so the response can flush first)
  if (credsChanged || deejAddressChanged) {
    deejDiscoveryDone = false;
    lastDiscoveryAttempt = millis() - 5000;
  }

  if (credsChanged) {
    wifiReconnectPending = true;
    wifiReconnectStart = 0;
  }

  server.send(200, "application/json", "{\"ok\":true}");
}

void loadSettings() {
  File f = SPIFFS.open("/settings.txt", "r");
  if (!f) return;

  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    int eq = line.indexOf('=');
    if (eq < 0) {
      // legacy format: a bare number was the saver mode
      saverMode = constrain(line.toInt(), 0, 1);
      continue;
    }

    String key = line.substring(0, eq); key.trim();
    String val = line.substring(eq + 1); val.trim();

    if (key == "saver") {
      saverMode = constrain(val.toInt(), 0, 1);
    } else if (key == "wifi_ssid") {
      if (val.length() > 0) wifiSsid = val;
    } else if (key == "wifi_pass") {
      wifiPass = val;
    } else if (key == "deej_ip") {
      deejIp = val;
    } else if (key == "deej_port") {
      int p = val.toInt();
      if (p > 0 && p < 65536) deejPort = p;
    }
  }
  f.close();
}

void handleGetSettings() {
  server.send(200, "application/json",
    String("{\"saver\":") + saverMode +
    ",\"wifi_ssid\":\"" + wifiSsid +
    "\",\"wifi_pass\":\"" + wifiPass +
    "\",\"deej_ip\":\"" + deejIp +
    "\",\"deej_port\":" + deejPort + "}");
}

void handleDisplayOff() {
  displayOff = true;
  u8g2.clearBuffer();
  u8g2.sendBuffer();
  u8g2.setPowerSave(1);
  server.send(200, "application/json", "{\"display\":\"off\"}");
}

void handleDisplayToggle() {
  displayOff = !displayOff;
  if (displayOff) {
    u8g2.clearBuffer();
    u8g2.sendBuffer();
    u8g2.setPowerSave(1);
  } else {
    u8g2.setPowerSave(0);
    u8g2.setContrast(255);
    lastActivity = millis();
    displayDirty = true;
  }
  server.send(200, "application/json", ("{\"display\":" + String(displayOff ? "off" : "on") + "}"));
}

void handleStatus() {
  server.send(200, "application/json", String("{\"deej\":") + (deejConnected ? "true" : "false") + "}");
}

void setupServer() {
  server.on("/", handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/channels", HTTP_GET, handleGetChannels);
  server.on("/api/channels", HTTP_POST, handleAddChannel);
  server.on("/api/channels", HTTP_DELETE, handleDeleteChannel);
  server.on("/api/channels", HTTP_PUT, handleRenameChannel);
  server.on("/api/reorder", HTTP_POST, handleReorder);
  server.on("/api/volume", HTTP_POST, handleSetVolume);
  server.on("/api/settings", HTTP_POST, handleSettings);
  server.on("/api/settings", HTTP_GET, handleGetSettings);
  server.on("/api/display/off", HTTP_POST, handleDisplayOff);
  server.on("/api/display/off", HTTP_GET, handleDisplayOff);
  server.on("/api/display/toggle", HTTP_POST, handleDisplayToggle);
  server.on("/api/display/toggle", HTTP_GET, handleDisplayToggle);
  server.begin();
}

// ═══════════════════════════════════════════════════════════════════
//  Display Drawing
// ═══════════════════════════════════════════════════════════════════

void drawDeejStatus(int x) {
  if (deejConnected) u8g2.drawDisc(x, 4, 3);
  else               u8g2.drawCircle(x, 4, 3);
}

void drawNavigate() {
  u8g2.clearBuffer();

  // deej link status dot, top-left
  drawDeejStatus(4);

  // tiny clock top-right
  time_t now = time(nullptr);
  struct tm* t = localtime(&now);
  u8g2.setFont(u8g2_font_helvR08_tr);
  char clockStr[6];
  sprintf(clockStr, "%02d:%02d", t->tm_hour, t->tm_min);
  int cw = u8g2.getStrWidth(clockStr);
  u8g2.setCursor(128 - cw - 2, 8);
  u8g2.print(clockStr);

  // 32x32 icon centered horizontally
  int iconX = (128 - ICON_SIZE) / 2;
  u8g2.drawXBMP(iconX, 2, ICON_SIZE, ICON_SIZE, ICONS[channels[selectedIndex].icon]);

  // channel name
  u8g2.setFont(u8g2_font_helvB14_tr);
  int tw = u8g2.getStrWidth(channels[selectedIndex].name);
  u8g2.setCursor((128 - tw) / 2, 46);
  u8g2.print(channels[selectedIndex].name);

  // volume percentage below name
  u8g2.setFont(u8g2_font_helvR08_tr);
  char volStr[8];
  sprintf(volStr, "%d%%", volumes[selectedIndex]);
  int vw = u8g2.getStrWidth(volStr);
  u8g2.setCursor((128 - vw) / 2, 62);
  u8g2.print(volStr);

  yield();
  u8g2.sendBuffer();
}

void drawAdjust() {
  u8g2.clearBuffer();

  int vol = volumes[selectedIndex];

  // 32x32 icon + channel name in top-left
  u8g2.drawXBMP(2, 2, ICON_SIZE, ICON_SIZE, ICONS[channels[selectedIndex].icon]);
  u8g2.setFont(u8g2_font_helvB12_tr);
  u8g2.setCursor(ICON_SIZE + 6, ICON_SIZE / 2 + 6);
  u8g2.print(channels[selectedIndex].name);

  // volume bar
  int bx = 8, by = ICON_SIZE + 2, bw = 112, bh = 14;
  u8g2.drawFrame(bx, by, bw, bh);
  int fillW = (bw - 2) * vol / 100;
  if (fillW > 0) {
    u8g2.drawBox(bx + 1, by + 1, fillW, bh - 2);
  }

  // percentage centered below bar
  u8g2.setFont(u8g2_font_helvR08_tr);
  char volStr[8];
  sprintf(volStr, "%d%%", vol);
  int tw = u8g2.getStrWidth(volStr);
  u8g2.setCursor((128 - tw) / 2, by + bh + 12);
  u8g2.print(volStr);

  // deej link status dot, top-right
  drawDeejStatus(124);
  yield();
  u8g2.sendBuffer();
}

void drawClock() {
  u8g2.clearBuffer();

  time_t now = time(nullptr);
  struct tm* t = localtime(&now);

  // large 24h time
  u8g2.setFont(u8g2_font_fub30_tn);
  char timeStr[6];
  sprintf(timeStr, "%02d:%02d", t->tm_hour, t->tm_min);
  int tw = u8g2.getStrWidth(timeStr);
  u8g2.setCursor((128 - tw) / 2, 38);
  u8g2.print(timeStr);

  // date line
  u8g2.setFont(u8g2_font_6x10_tr);
  const char* months[] = {"JAN","FEB","MAR","APR","MAY","JUN","JUL","AUG","SEP","OCT","NOV","DEC"};
  const char* days[]   = {"SUN","MON","TUE","WED","THU","FRI","SAT"};
  char dateStr[24];
  sprintf(dateStr, "%s %02d %s %04d", days[t->tm_wday], t->tm_mday, months[t->tm_mon], t->tm_year + 1900);
  int dw = u8g2.getStrWidth(dateStr);
  u8g2.setCursor((128 - dw) / 2, 60);
  u8g2.print(dateStr);
  yield();
  u8g2.sendBuffer();
}

void drawDisplay() {
  if (channelCount == 0) {
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.setCursor(20, 32);
    u8g2.print("No channels configured");
    u8g2.setCursor(10, 50);
    u8g2.print("Use web interface to add");
    u8g2.sendBuffer();
    return;
  }

  switch (mode) {
    case NAVIGATE:    drawNavigate();    break;
    case ADJUST:      drawAdjust();      break;
    case CLOCK:       drawClock();       break;
    case SCREENSAVER: break;  // handled by runSaverAnimation()
  }
}

// ═══════════════════════════════════════════════════════════════════
//  Encoder & Button
// ═══════════════════════════════════════════════════════════════════

// encoder interrupts: a quadrature decoder that counts complete detent cycles,
// so no clicks are lost while the loop is busy (OLED redraws, web handling) and
// no clicks are invented by switch bounce. bounce retraces transitions, which
// cancel out in the lookup table below, so no time-based debounce is needed
// non-const so it lives in RAM: the ISR must not read flash (a flash read during
// a SPIFFS write would crash the ESP8266)
static int8_t encTransitionTable[16] = {
   0, -1, 1, 0,
   1,  0, 0, -1,
  -1,  0, 0,  1,
   0,  1, -1, 0
};

ICACHE_RAM_ATTR void encoderISR() {
  // state bits: A (ENCODER_A = D5 = GPIO14) is the MSB, B (ENCODER_B = D6 = GPIO12) the LSB
  uint8_t a = (GPIO_REG_READ(GPIO_IN_ADDRESS) >> 14) & 1;
  uint8_t b = (GPIO_REG_READ(GPIO_IN_ADDRESS) >> 12) & 1;
  uint8_t state = (a << 1) | b;

  // +1/-1 per valid quadrature step, 0 for invalid (glitch) transitions.
  // a full detent click is four steps, so the loop divides by 4
  encoderPos += encTransitionTable[(encLastState << 2) | state];
  encLastState = state;
}

void readEncoder() {
  // encoderPos counts quadrature transitions; a full detent click is four of them.
  // divide the accumulated difference by 4 and keep the raw position, so partial
  // cycles carry over instead of being lost or double-counted
  int delta = (encoderPos - lastEncoderPos) / 4;

  if (delta != 0) {
    lastEncoderPos += delta * 4;

    lastActivity = millis();
    if (mode == SCREENSAVER) { mode = savedMode; u8g2.setContrast(255); displayDirty = true; return; }

    if (mode == CLOCK) {
      mode = NAVIGATE;
      displayDirty = true;
      return;
    }

    if (mode == NAVIGATE) {
      selectedIndex += delta;
      if (selectedIndex < 0) selectedIndex = channelCount - 1;
      if (selectedIndex >= channelCount) selectedIndex = 0;

    } else if (mode == ADJUST) {
      int step = VOLUME_STEP;
      unsigned long now = millis();
      static unsigned long lastStepTime = 0;
      if (now - lastStepTime < 80) step = 5;
      lastStepTime = now;

      int newVol = volumes[selectedIndex] + (delta > 0 ? step : -step);
      if (newVol < 0) newVol = 0;
      if (newVol > 100) newVol = 100;
      if (newVol != volumes[selectedIndex]) {
        volumes[selectedIndex] = newVol;
        volumesDirty = true;
      }
        }

    displayDirty = true;
  }
}

void readButton() {
  static bool longPressFired = false;
  bool pressed = (digitalRead(ENCODER_PUSH) == LOW);
  unsigned long now = millis();

  if (pressed && !buttonPressed && (now - lastButtonTime > BUTTON_DEBOUNCE)) {
    buttonPressed = true;
    lastButtonTime = now;
    buttonDownStart = now;
    longPressFired = false;
  }

  if (pressed && buttonPressed && !longPressFired) {
    if (mode != CLOCK && (now - buttonDownStart >= LONG_PRESS_MS)) {
      mode = CLOCK;
      longPressFired = true;
      lastActivity = millis();
      displayDirty = true;
    }
    return;
  }

  if (!pressed && buttonPressed) {
    buttonPressed = false;

    if (!longPressFired) {
      lastActivity = millis();
      if (mode == SCREENSAVER) {
        mode = savedMode;
        u8g2.setContrast(255);
      } else if (mode == CLOCK) {
        mode = NAVIGATE;
      } else if (mode == NAVIGATE) {
        mode = ADJUST;
      } else {
        mode = NAVIGATE;
      }
      displayDirty = true;
    }
  }
}

// ═══════════════════════════════════════════════════════════════════
//  deej link (WebSocket over WiFi, discovered via mDNS)
// ═══════════════════════════════════════════════════════════════════

bool discoverDeej() {
  if (!wifiConnected) return false;

  // manual deej address configured in the web UI? skip mDNS - some routers
  // don't bridge multicast between WiFi clients and wired devices
  if (deejIp.length() > 0 && deejIp != "auto") {
    IPAddress ip;
    if (!ip.fromString(deejIp)) return false;
    webSocket.begin(ip, deejPort, "/");
    webSocket.onEvent(webSocketEvent);
    webSocket.setReconnectInterval(3000);
    deejDiscoveryDone = true;
    return true;
  }

  int n = MDNS.queryService("deej", "tcp", 2500);
  if (n <= 0) return false;
  IPAddress ip = MDNS.answerIP(0);
  uint16_t port = MDNS.answerPort(0);
  if ((uint32_t)ip == 0) return false;
  webSocket.begin(ip, port, "/");
  webSocket.onEvent(webSocketEvent);
  webSocket.setReconnectInterval(3000);
  deejDiscoveryDone = true;
  return true;
}

void webSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:    deejConnected = true;  break;
    case WStype_DISCONNECTED:
    case WStype_ERROR:        deejConnected = false; break;
    default: break;
  }
}

// ═══════════════════════════════════════════════════════════════════
//  Slider Output (deej format)
// ═══════════════════════════════════════════════════════════════════

void sendSliderValues() {
  // "p"-prefixed pipe-delimited exact percentages (0-100) - a stepped rotary
  // encoder has no analog noise, so sending raw 0-1023 values would lose
  // precision in deej's conversion (e.g. 4% -> 40/1023 -> 3%)
  String line = "p";
  for (int i = 0; i < channelCount; i++) {
    line += volumes[i];
    if (i < channelCount - 1) {
      line += "|";
    }
  }
  if (deejConnected) webSocket.sendTXT(line);
  yield();
}

// ═══════════════════════════════════════════════════════════════════
//  Setup & Loop
// ═══════════════════════════════════════════════════════════════════

void setup() {
  Serial.begin(9600);
  delay(500);  // power stabilization

  // init I2C for OLED - 400kHz is the SH1106 spec maximum and gives 4x faster
  // redraws than the 100kHz Wire default (full 8-page buffer send: ~80ms -> ~20ms)
  Wire.begin(D2, D1);
  Wire.setClock(400000);

  // init display
  u8g2.begin();
  u8g2.setContrast(255);
  yield();

  // init encoder pins
  pinMode(ENCODER_A, INPUT_PULLUP);
  pinMode(ENCODER_B, INPUT_PULLUP);
  pinMode(ENCODER_PUSH, INPUT_PULLUP);

  // quadrature decode from interrupts on both channels - every state change is
  // seen, so bounce cancels out and no click is ever lost to a redraw
  encLastState = ((GPIO_REG_READ(GPIO_IN_ADDRESS) >> 14) & 1) << 1
               | ((GPIO_REG_READ(GPIO_IN_ADDRESS) >> 12) & 1);
  attachInterrupt(digitalPinToInterrupt(ENCODER_A), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENCODER_B), encoderISR, CHANGE);

  // init SPIFFS and load channels
  if (!SPIFFS.begin()) {
    SPIFFS.format();
    SPIFFS.begin();
  }
  loadChannels();
  loadSettings();
  yield();

  // WiFi and web server
  WiFi.persistent(false);
  setupWiFi();
  yield();
  syncTime();
  setupServer();

  // deej discovery over mDNS
  if (wifiConnected) MDNS.begin("deej-esp");
  lastDiscoveryAttempt = millis() - 5000;  // trigger first discovery right away
  discoverDeej();

  // initial display
  lastActivity = millis();
  drawDisplay();
}

void loop() {
  readEncoder();
  readButton();

  // wake from display-off on any input
  if (displayOff) {
    bool wake = (encoderPos != lastEncoderPos) || (digitalRead(ENCODER_PUSH) == LOW);
    if (wake) {
      displayOff = false;
      u8g2.setPowerSave(0);
      u8g2.setContrast(255);
      lastActivity = millis();
    }
    if (displayOff) {
      if (encoderPos != lastEncoderPos) lastEncoderPos = encoderPos;
      server.handleClient();
      delay(1);
      yield();
      return;
    }
  }

  // screensaver after 20s idle
  if (mode != SCREENSAVER && mode != CLOCK && millis() - lastActivity > SAVER_IDLE_MS) {
    savedMode = mode;
    mode = SCREENSAVER;
    if (saverMode == 1) {
      // dim mode: lower contrast via I2C command
      Wire.beginTransmission(0x3C); Wire.write(0x00);
      u8g2.setContrast(0);
    } else {
      saverAnimIdx = 0;
      saverStepTime = millis();
      resetEyes(false);
      eyeSleep();
      displayDirty = true;
    }
  }

  // screensaver animation
  if (mode == SCREENSAVER && saverMode == 0) {
    runSaverAnimation();
  }

  // clock auto-dismiss after timeout
  static unsigned long clockEntered = 0;
  if (mode == CLOCK) {
    if (clockEntered == 0) clockEntered = millis();
    if (millis() - clockEntered >= CLOCK_TIMEOUT_MS) {
      mode = NAVIGATE;
      displayDirty = true;
      clockEntered = 0;
    }
  } else {
    clockEntered = 0;
  }

  if (displayDirty) {
    static unsigned long lastDraw = 0;
    if (millis() - lastDraw > 20) {
      drawDisplay();
      lastDraw = millis();
      displayDirty = false;
    }
  }

  // send slider values every 50ms
  unsigned long now = millis();
  if (now - lastSerialSend >= 50) {
    sendSliderValues();
    lastSerialSend = now;
  }

  // keep the deej websocket alive, retrying discovery until deej is found
  if (wifiConnected) {
    if (!deejDiscoveryDone && millis() - lastDiscoveryAttempt >= 5000) {
      lastDiscoveryAttempt = millis();
      discoverDeej();
    }
    if (deejDiscoveryDone) webSocket.loop();
    MDNS.update();
  }

  // persist volumes periodically so the ESP restores the last state on boot
  if (volumesDirty && millis() - lastVolumeSave >= VOLUME_SAVE_INTERVAL) {
    saveChannels();
  }

  server.handleClient();

  // apply wifi credential changes from the web UI, without blocking the loop
  if (wifiReconnectPending) {
    if (wifiReconnectStart == 0) {
      wifiReconnectStart = millis();
      WiFi.disconnect();
      WiFi.mode(WIFI_AP_STA);
      WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
      Serial.println("WiFi: reconnecting to " + wifiSsid);
    }

    if (WiFi.status() == WL_CONNECTED) {
      wifiConnected = true;
      wifiReconnectPending = false;
      wifiReconnectStart = 0;
      MDNS.begin("deej-esp");
      Serial.print("WiFi: STA ");
      Serial.println(WiFi.localIP());
    } else if (millis() - wifiReconnectStart > 15000) {
      // give up and fall back to AP mode
      wifiConnected = false;
      wifiReconnectPending = false;
      wifiReconnectStart = 0;
      if (!(WiFi.getMode() & WIFI_AP)) {
        WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
        WiFi.softAP(AP_SSID, AP_PASS);
        Serial.println("WiFi: AP " + String(AP_SSID));
      }
    }
  }

  yield();
}



