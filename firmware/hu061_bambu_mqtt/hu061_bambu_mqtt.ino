#include <ESP8266WiFi.h>
#include <ESP8266WiFiMulti.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <WiFiClientSecureBearSSL.h>
#include <EEPROM.h>
#include <Wire.h>
#include "SSD1306Wire.h"

// HU-061 Pinout: OLED I2C on GPIO0 (SDA), GPIO2 (SCL); KEY1 button on GPIO3 (RX)
static const int OLED_SDA = 0;
static const int OLED_SCL = 2;
static const int BTN_PIN  = 3;

SSD1306Wire display(0x3c, OLED_SDA, OLED_SCL);
ESP8266WiFiMulti wifiMulti;
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;

String dbgLog;
void logDbg(const String& msg) {
  String line = "[" + String(millis() / 1000) + "s] " + msg;
  Serial.println(line);
  if (dbgLog.length() > 1400) dbgLog = dbgLog.substring(dbgLog.length() - 900);
  dbgLog += line + "\n";
}

struct Config {
  uint32_t magic;
  char ssid[33];
  char pass[65];
  char ssid2[33];
  char pass2[65];
  char ssid3[33];
  char pass3[65];
  char host[65];    // Printer IP (LAN) or us.mqtt.bambulab.com (Cloud)
  char serial[32];  // Printer Serial Number
  char user[32];    // "bblp" for LAN, or u_xxx for Cloud
  char token[512];  // LAN Access Code (8 chars) or Cloud JWT Token
};

static const uint32_t CFG_MAGIC = 0x424D5133;
Config cfg;
bool apMode = false;
bool portalActive = false;
bool forceApBoot = false;
uint8_t currentPage = 0;
unsigned long bootMs = 0;
unsigned long mqttFailStartMs = 0;

struct RtcState {
  uint32_t magic;
  uint8_t page;
  uint8_t bootPending;
};

bool checkResetBehavior() {
  RtcState rs;
  ESP.rtcUserMemoryRead(0, (uint32_t*)&rs, sizeof(rs));
  bool dbl = false;
  if (rs.magic != 0x55AA1234) {
    rs.magic = 0x55AA1234;
    rs.page = 0;
  } else if (rs.bootPending == 1) {
    dbl = true;
  } else {
    rs.page = (rs.page + 1) % 3;
  }
  currentPage = rs.page;
  rs.bootPending = 1;
  ESP.rtcUserMemoryWrite(0, (uint32_t*)&rs, sizeof(rs));
  return dbl;
}

void clearBootPending() {
  RtcState rs;
  rs.magic = 0x55AA1234;
  rs.page = currentPage;
  rs.bootPending = 0;
  ESP.rtcUserMemoryWrite(0, (uint32_t*)&rs, sizeof(rs));
}

// Live printer state
struct PrinterState {
  char gcodeState[16] = "WAIT";
  char filename[32] = "--";
  char printerWifi[12] = "--";
  int percent = -1;
  int remainingMin = -1;
  int layer = -1;
  int totalLayers = -1;
  int nozzleTemp = -1;
  int nozzleTarget = -1;
  int bedTemp = -1;
  int bedTarget = -1;
  int spdMag = 100;
  int spdLvl = 2;
  uint32_t printError = 0;
  unsigned long lastMsgMs = 0;
} st;

BearSSL::WiFiClientSecure tls;
bool mqttConnected = false;
unsigned long lastReconnectMs = 0;
unsigned long lastPingMs = 0;
unsigned long lastPushAllMs = 0;
unsigned long lastDrawMs = 0;

void loadConfig() {
  EEPROM.begin(1024);
  EEPROM.get(0, cfg);
  if (cfg.magic != CFG_MAGIC) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.magic = CFG_MAGIC;
    strcpy(cfg.user, "bblp");
  }
}

void saveConfig() {
  cfg.magic = CFG_MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
}

void drawCenterText(int y, const String& s, const uint8_t* font = ArialMT_Plain_10) {
  display.setFont(font);
  display.setTextAlignment(TEXT_ALIGN_CENTER);
  display.drawString(64, y, s);
}

void drawBambuLogo12(int x, int y) {
  // Left bamboo stalk (angled cut lower)
  display.fillRect(x, y, 5, 6);
  display.fillRect(x, y + 8, 5, 4);
  // Right bamboo stalk (angled cut higher)
  display.fillRect(x + 7, y, 5, 4);
  display.fillRect(x + 7, y + 6, 5, 6);
}

void drawBambuSplash() {
  display.clear();
  int x = 50, y = 4;
  // 28x28 Bambu Lab stylized bamboo mark
  display.fillRect(x, y, 12, 14);
  display.fillRect(x, y + 18, 12, 10);
  display.fillRect(x + 16, y, 12, 10);
  display.fillRect(x + 16, y + 14, 12, 14);
  drawCenterText(38, "Bambu Lab", ArialMT_Plain_16);
  display.display();
}

void drawWifiBars(int x, int yBottom, int rssi, bool ok) {
  if (!ok) {
    display.setFont(ArialMT_Plain_10);
    display.setTextAlignment(TEXT_ALIGN_RIGHT);
    display.drawString(128, yBottom - 10, "NO WIFI");
    return;
  }
  int bars = (rssi > -55) ? 4 : (rssi > -68) ? 3 : (rssi > -80) ? 2 : 1;
  for (int i = 0; i < 4; i++) {
    int h = (i + 1) * 2 + 1;
    if (i < bars) display.fillRect(x + i * 3, yBottom - h, 2, h);
    else display.drawRect(x + i * 3, yBottom - h, 2, h);
  }
}

void drawStatusScreen() {
  display.clear();
  if (apMode && !mqttConnected) {
    // Yellow zone (0..15): title
    drawCenterText(0, "HU-061 SETUP", ArialMT_Plain_16);
    // Cyan zone (16..63)
    display.drawHorizontalLine(0, 17, 128);
    drawCenterText(20, "AP: HU061-Bambu", ArialMT_Plain_10);
    String staLine = (WiFi.status() == WL_CONNECTED)
      ? (WiFi.SSID().substring(0, 12) + ": " + WiFi.localIP().toString())
      : (strlen(cfg.ssid) ? (String(cfg.ssid).substring(0, 14) + ": NO") : "WiFi: Chua luu");
    drawCenterText(33, staLine, ArialMT_Plain_10);
    drawCenterText(48, "192.168.4.1", ArialMT_Plain_10);
    display.display();
    return;
  }

  // --- Yellow Header (y = 0..15) ---
  int page = mqttConnected ? (int)currentPage : 0;

  drawBambuLogo12(0, 0);
  display.setFont(ArialMT_Plain_10);
  display.setTextAlignment(TEXT_ALIGN_LEFT);
  String topState;
  if (!mqttConnected) {
    topState = (WiFi.status() == WL_CONNECTED) ? "CONNECTING" : "WIFI...";
  } else if (st.printError != 0) {
    topState = "ERR!";
  } else if (page == 1) {
    topState = "JOB & SPEED";
  } else if (page == 2) {
    topState = "TEMPS & NET";
  } else {
    topState = String(st.gcodeState);
    if (topState == "RUNNING") topState = "PRINTING";
    else if (topState == "FINISH") topState = "DONE!";
  }
  display.drawString(15, 0, topState);

  display.setTextAlignment(TEXT_ALIGN_RIGHT);
  display.drawString(128, 0, st.percent >= 0 ? (String(st.percent) + "%") : "--%");

  int pct = (st.percent >= 0 && st.percent <= 100) ? st.percent : 0;
  display.drawProgressBar(0, 12, 127, 4, pct);

  if (page == 0) {
    // --- Page 1: 2-Column Dashboard ---
    display.setFont(ArialMT_Plain_10);
    display.setTextAlignment(TEXT_ALIGN_LEFT);
    display.drawString(1, 18, "LAYER");
    display.drawString(68, 18, "TIME LEFT");
    display.drawVerticalLine(63, 19, 29);

    display.setFont(ArialMT_Plain_16);
    String layerVal = (st.layer >= 0) ? (String(st.layer) + (st.totalLayers > 0 ? "/" + String(st.totalLayers) : "")) : "--/--";
    display.drawString(1, 29, layerVal);

    String timeVal = "--";
    if (st.remainingMin >= 0) {
      int h = st.remainingMin / 60;
      int m = st.remainingMin % 60;
      timeVal = (h > 0) ? (String(h) + "h " + String(m) + "m") : (String(m) + "m");
    }
    display.drawString(68, 29, timeVal);

    display.drawHorizontalLine(0, 50, 128);
    display.setFont(ArialMT_Plain_10);
    display.setTextAlignment(TEXT_ALIGN_LEFT);
    String nStr = "N:" + (st.nozzleTemp >= 0 ? String(st.nozzleTemp) + "C" : "--");
    String bStr = "B:" + (st.bedTemp >= 0 ? String(st.bedTemp) + "C" : "--");
    display.drawString(0, 53, nStr + "  " + bStr);

    display.setTextAlignment(TEXT_ALIGN_RIGHT);
    String modeTag = (strstr(cfg.host, "bambulab") != nullptr) ? "CLD" : "LAN";
    display.drawString(112, 53, modeTag);
    drawWifiBars(116, 63, WiFi.RSSI(), WiFi.status() == WL_CONNECTED);
  } else if (page == 1) {
    // --- Page 2: Job Filename & Speed ---
    display.setFont(ArialMT_Plain_10);
    display.setTextAlignment(TEXT_ALIGN_LEFT);
    String fn = String(st.filename);
    if (fn.length() > 21) fn = fn.substring(0, 20) + "..";
    display.drawString(0, 18, "FILE: " + fn);

    const char* spdName = (st.spdLvl == 1) ? "SILENT" : (st.spdLvl == 3) ? "SPORT" : (st.spdLvl == 4) ? "LUDIC" : "STD";
    display.drawString(0, 32, "SPD : " + String(st.spdMag) + "% (" + spdName + ")");

    display.drawHorizontalLine(0, 50, 128);
    String errStr = (st.printError == 0) ? "ERR: OK" : ("ERR: 0x" + String(st.printError, HEX));
    display.drawString(0, 53, errStr);
    display.setTextAlignment(TEXT_ALIGN_RIGHT);
    display.drawString(128, 53, "2/3");
  } else {
    // --- Page 3: Target Temps & Network ---
    display.setFont(ArialMT_Plain_10);
    display.setTextAlignment(TEXT_ALIGN_LEFT);
    String ns = "NOZ: " + (st.nozzleTemp >= 0 ? String(st.nozzleTemp) : "--") + "/" + (st.nozzleTarget >= 0 ? String(st.nozzleTarget) : "--") + "C";
    String bs = "BED: " + (st.bedTemp >= 0 ? String(st.bedTemp) : "--") + "/" + (st.bedTarget >= 0 ? String(st.bedTarget) : "--") + "C";
    display.drawString(0, 17, ns);
    display.drawString(0, 28, bs);
    display.drawString(0, 39, "P-WIFI: " + String(st.printerWifi));

    display.drawHorizontalLine(0, 50, 128);
    display.drawString(0, 53, "IP: " + WiFi.localIP().toString());
    display.setTextAlignment(TEXT_ALIGN_RIGHT);
    display.drawString(128, 53, "3/3");
  }

  display.display();
}

// --- Web Config Portal ---
String htmlEscape(const char* s) {
  String out;
  for (size_t i = 0; s[i]; i++) {
    if (s[i] == '"') out += "&quot;";
    else if (s[i] == '<') out += "&lt;";
    else out += s[i];
  }
  return out;
}

void handleRoot() {
  String wifiSt = (WiFi.status() == WL_CONNECTED)
    ? ("<span style='color:#3fb950'>Connected</span> (" + WiFi.SSID() + " &middot; " + WiFi.localIP().toString() + " &middot; " + String(WiFi.RSSI()) + "dBm)")
    : ("<span style='color:#f85149'>Disconnected</span> (" + String(strlen(cfg.ssid) ? htmlEscape(cfg.ssid) : String("chua luu")) + ")");
  String mqttSt = mqttConnected ? "<span style='color:#3fb950'>Connected</span>" : "<span style='color:#d29922'>Disconnected</span>";

  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
                "<style>body{font-family:system-ui,sans-serif;background:#121417;color:#e6edf3;max-width:420px;margin:16px auto;padding:0 12px}"
                ".card{background:#1b1f24;border:1px solid #2d333b;border-radius:10px;padding:14px;margin-bottom:12px}"
                ".st{font-size:13px;line-height:1.6;padding:8px 10px;background:#0d1117;border-radius:6px;border:1px solid #30363d}"
                "h3{margin:0 0 10px;color:#00ae42;font-size:15px}label{font-size:12px;color:#8b949e;display:block;margin-top:6px}"
                "input,select,button{width:100%;padding:8px;margin:4px 0 8px;box-sizing:border-box;border-radius:6px;border:1px solid #30363d;background:#0d1117;color:#e6edf3}"
                "button{background:#00ae42;border:none;font-weight:600;color:#fff;cursor:pointer;margin-top:6px}"
                ".btn2{background:#30363d}a{color:#58a6ff;text-decoration:none}</style></head><body>"

                "<div class='card'><h3>HU-061 BambuMQTT</h3>"
                "<div class='st'>WiFi: " + wifiSt + "<br>MQTT: " + mqttSt + "</div></div>"

                "<div class='card'><h3>1. Cai dat Wi-Fi (toi da 3 mang)</h3>"
                "<form method='POST' action='/savewifi'>"
                "<label>WiFi 1 (bat buoc)</label><input name='ssid' value='" + htmlEscape(cfg.ssid) + "' placeholder='Ten WiFi 2.4GHz' required>"
                "<input name='pass' type='password' value='" + htmlEscape(cfg.pass) + "' placeholder='Mat khau WiFi 1'>"
                "<label>WiFi 2 (tuy chon)</label><input name='ssid2' value='" + htmlEscape(cfg.ssid2) + "' placeholder='WiFi cong ty / du phong'>"
                "<input name='pass2' type='password' value='" + htmlEscape(cfg.pass2) + "' placeholder='Mat khau WiFi 2'>"
                "<label>WiFi 3 (tuy chon)</label><input name='ssid3' value='" + htmlEscape(cfg.ssid3) + "' placeholder='Hotspot dien thoai'>"
                "<input name='pass3' type='password' value='" + htmlEscape(cfg.pass3) + "' placeholder='Mat khau WiFi 3'>"
                "<button type='submit'>Luu Wi-Fi &amp; Ket noi</button></form></div>"

                "<div class='card'><h3>2A. Dang nhap Bambu Cloud (Tu dong)</h3>"
                "<form method='POST' action='/cloudlogin'>"
                "<label>Khu vuc</label><select name='region'><option value='global'>Global (us.mqtt.bambulab.com)</option>"
                "<option value='cn'>China (cn.mqtt.bambulab.com)</option></select>"
                "<label>Bambu Email</label><input name='email' type='email' placeholder='email@domain.com' required>"
                "<label>Mat khau (bo trong neu dung ma Email)</label><input name='cpass' type='password' placeholder='Tuy chon'>"
                "<label>Ma xac thuc Email (6 so)</label><input name='code' placeholder='123456'>"
                "<label>Printer Serial (SN)</label><input name='serial' value='" + htmlEscape(cfg.serial) + "' placeholder='03919A...' required>"
                "<button type='submit' name='act' value='sendcode' class='btn2'>Gui Ma Email (khong can Pass)</button>"
                "<button type='submit' name='act' value='login'>Login &amp; Lay Token</button></form></div>"

                "<div class='card'><h3>2B. Nhap thu cong (LAN hoac Token)</h3>"
                "<form method='POST' action='/savemqtt'>"
                "<label>Printer IP (LAN) hoac Cloud Host</label><input name='host' value='" + htmlEscape(cfg.host) + "' placeholder='192.168.1.x hoac us.mqtt.bambulab.com' required>"
                "<label>Printer Serial (SN)</label><input name='serial' value='" + htmlEscape(cfg.serial) + "' required>"
                "<label>MQTT User (bblp cho LAN)</label><input name='user' value='" + htmlEscape(cfg.user) + "' required>"
                "<label>Access Code (8 ky tu) / Cloud Token</label><input name='token' type='password' value='" + htmlEscape(cfg.token) + "' required>"
                "<button type='submit'>Luu MQTT &amp; Khoi dong lai</button></form></div>"

                "<p style='text-align:center'><a href='/debug'>Debug Log</a> &middot; <a href='/update'>OTA Update (.bin)</a></p></body></html>";
  server.send(200, "text/html", html);
}

void handleDebug() {
  String out = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta http-equiv='refresh' content='3'>"
               "<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
               "<body style='font-family:monospace;padding:12px;background:#111;color:#0f0'>"
               "<h3>HU-061 WiFi Debug</h3>"
               "WiFi: " + String(WiFi.status() == WL_CONNECTED ? "OK" : "NO") + " | IP: " + WiFi.localIP().toString() +
               " | RSSI: " + String(WiFi.RSSI()) + "dBm | Heap: " + String(ESP.getFreeHeap()) + "B<br>"
               "MQTT: " + String(mqttConnected ? "CONNECTED" : "DISCONNECTED") +
               " | Host: " + htmlEscape(cfg.host) + " | User: " + htmlEscape(cfg.user) +
               " | TokLen: " + String(strlen(cfg.token)) + "<br>"
               "State: " + String(st.gcodeState) + " | " + String(st.percent) + "% | L:" +
               String(st.layer) + "/" + String(st.totalLayers) + " | T:" + String(st.remainingMin) + "m"
               " | N:" + String(st.nozzleTemp) + " B:" + String(st.bedTemp) + "<hr>"
               "<pre>" + dbgLog + "</pre>"
               "<a style='color:#0cf' href='/'>Back</a> | <a style='color:#0cf' href='/update'>OTA Update</a>"
               "</body></html>";
  server.send(200, "text/html", out);
}

static int b64Val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;
  if (c == '/' || c == '_') return 63;
  return -1;
}

String decodeJwtPayload(const String& jwt) {
  int d1 = jwt.indexOf('.');
  int d2 = jwt.indexOf('.', d1 + 1);
  if (d1 < 0 || d2 <= d1) return "";
  String b64 = jwt.substring(d1 + 1, d2);
  String out;
  int val = 0, valb = -8;
  for (size_t i = 0; i < b64.length(); i++) {
    int d = b64Val(b64[i]);
    if (d == -1) break;
    val = (val << 6) + d;
    valb += 6;
    if (valb >= 0) {
      out += (char)((val >> valb) & 0xFF);
      valb -= 8;
    }
  }
  return out;
}

String extractJsonStr(const String& json, const char* key) {
  String pat = String("\"") + key + "\"";
  int p = json.indexOf(pat);
  if (p < 0) return "";
  p = json.indexOf(':', p + pat.length());
  if (p < 0) return "";
  p++;
  while (p < (int)json.length() && (json[p] == ' ' || json[p] == '\t')) p++;
  if (p >= (int)json.length()) return "";
  if (json[p] == '"') {
    int e = json.indexOf('"', p + 1);
    return (e > p) ? json.substring(p + 1, e) : "";
  }
  int e = p;
  while (e < (int)json.length() && json[e] != ',' && json[e] != '}') e++;
  String v = json.substring(p, e);
  v.trim();
  return v;
}

bool bambuApiReq(const char* method, const char* apiHost, const char* path, const String& body, const String& authToken, int& httpCode, String& respBody) {
  tls.stop();
  mqttConnected = false;
  tls.setInsecure();
  tls.setBufferSizes(2048, 1024);
  if (!tls.connect(apiHost, 443)) return false;

  String req = String(method) + " " + path + " HTTP/1.1\r\n"
               "Host: " + apiHost + "\r\n"
               "User-Agent: bambu-printer-statusbar/1.2.0\r\n"
               "X-BBL-Client-Name: bambu-printer-statusbar\r\n"
               "X-BBL-Client-Type: ide-extension\r\n"
               "X-BBL-Client-Version: 01.02.00.00\r\n"
               "Accept: application/json\r\n";
  if (authToken.length() > 0) {
    req += "Authorization: Bearer " + authToken + "\r\n";
  }
  if (body.length() > 0) {
    req += "Content-Type: application/json\r\n"
           "Content-Length: " + String(body.length()) + "\r\n";
  }
  req += "Connection: close\r\n\r\n";
  if (body.length() > 0) req += body;
  tls.print(req);

  String statusLine = tls.readStringUntil('\n');
  int sp = statusLine.indexOf(' ');
  httpCode = (sp > 0) ? statusLine.substring(sp + 1).toInt() : 0;

  while (tls.connected() || tls.available()) {
    String h = tls.readStringUntil('\n');
    if (h == "\r" || h.length() == 0) break;
  }
  respBody = "";
  unsigned long t0 = millis();
  while ((tls.connected() || tls.available()) && millis() - t0 < 8000) {
    while (tls.available()) {
      char c = (char)tls.read();
      if (respBody.length() < 2048) respBody += c;
    }
    yield();
  }
  tls.stop();
  return true;
}

bool bambuApiPost(const char* apiHost, const char* path, const String& body, int& httpCode, String& respBody) {
  return bambuApiReq("POST", apiHost, path, body, "", httpCode, respBody);
}

void handleCloudLogin() {
  if (WiFi.status() != WL_CONNECTED) {
    server.send(400, "text/html", "<h3>Chua ket noi WiFi nha! Hay luu WiFi o form tren truoc.</h3><a href='/'>Quay lai</a>");
    return;
  }
  String region = server.arg("region");
  String email = server.arg("email");
  String cpass = server.arg("cpass");
  String code = server.arg("code");
  String serial = server.arg("serial");
  String act = server.arg("act");
  email.trim(); code.trim(); serial.trim();

  const char* apiHost = (region == "cn") ? "api.bambulab.cn" : "api.bambulab.com";
  const char* mqttHost = (region == "cn") ? "cn.mqtt.bambulab.com" : "us.mqtt.bambulab.com";

  if (act == "sendcode") {
    int c2 = 0; String r2;
    if (!bambuApiPost(apiHost, "/v1/user-service/user/sendemail/code", "{\"email\":\"" + email + "\",\"type\":\"codeLogin\"}", c2, r2)) {
      server.send(500, "text/html", "<h3>Khong ket noi duoc api.bambulab.com</h3><a href='/'>Quay lai</a>");
      return;
    }
    if (c2 >= 200 && c2 < 300) {
      server.send(200, "text/html", "<h3>Da gui ma 6 so ve " + email + "! Quay lai nhap ma vao o Email Verify Code roi bam Login & Lay Token.</h3><a href='/'>Quay lai</a>");
    } else {
      server.send(c2 > 0 ? c2 : 500, "text/html", "<h3>Loi gui ma HTTP " + String(c2) + ": " + extractJsonStr(r2, "message") + "</h3><a href='/'>Quay lai</a>");
    }
    return;
  }

  String body;
  if (code.length() > 0) {
    body = "{\"account\":\"" + email + "\",\"code\":\"" + code + "\"}";
  } else {
    body = "{\"account\":\"" + email + "\",\"password\":\"" + cpass + "\",\"apiError\":\"\"}";
  }

  int httpCode = 0;
  String resp;
  if (!bambuApiPost(apiHost, "/v1/user-service/user/login", body, httpCode, resp)) {
    server.send(500, "text/html", "<h3>Khong ket noi duoc api.bambulab.com</h3><a href='/'>Quay lai</a>");
    return;
  }

  if (httpCode == 403 || httpCode == 429) {
    server.send(403, "text/html", "<h3>Bi Cloudflare chan (HTTP " + String(httpCode) + "). Hay dan Token thu cong o form tren.</h3><a href='/'>Quay lai</a>");
    return;
  }

  String tok = extractJsonStr(resp, "accessToken");
  if (tok.length() > 20) {
    String payload = decodeJwtPayload(tok);
    String uname = extractJsonStr(payload, "username");
    if (uname.length() == 0) {
      String uid = extractJsonStr(payload, "uid");
      if (uid.length() > 0) uname = uid.startsWith("u_") ? uid : ("u_" + uid);
    }
    if (uname.length() == 0) {
      int pc = 0; String pr;
      if (bambuApiReq("GET", apiHost, "/v1/design-user-service/my/preference", "", tok, pc, pr)) {
        String uid = extractJsonStr(pr, "uid");
        if (uid.length() > 0) uname = uid.startsWith("u_") ? uid : ("u_" + uid);
        logDbg("Pref HTTP " + String(pc) + " uid=" + uid);
      }
    }
    if (uname.length() == 0) {
      logDbg("JWT len=" + String(tok.length()) + " p=" + payload.substring(0, 80));
      server.send(500, "text/html", "<h3>Lay duoc Token nhung khong doc duoc UID.</h3><a href='/debug'>Xem /debug</a> | <a href='/'>Quay lai</a>");
      return;
    }
    strlcpy(cfg.host, mqttHost, sizeof(cfg.host));
    if (serial.length() > 0) strlcpy(cfg.serial, serial.c_str(), sizeof(cfg.serial));
    strlcpy(cfg.user, uname.c_str(), sizeof(cfg.user));
    strlcpy(cfg.token, tok.c_str(), sizeof(cfg.token));
    saveConfig();
    server.send(200, "text/html", "<h3>Dang nhap thanh cong! User: " + uname + "<br>Dang khoi dong lai...</h3>");
    delay(800);
    ESP.restart();
    return;
  }

  String ltype = extractJsonStr(resp, "loginType");
  if (ltype == "verifyCode") {
    int c2 = 0; String r2;
    bambuApiPost(apiHost, "/v1/user-service/user/sendemail/code", "{\"email\":\"" + email + "\",\"type\":\"codeLogin\"}", c2, r2);
    server.send(200, "text/html", "<h3>Bambu Lab da gui ma 6 so ve email. Quay lai va nhap vao o Email Verify Code!</h3><a href='/'>Quay lai</a>");
    return;
  }

  String err = extractJsonStr(resp, "message");
  if (err.length() == 0) err = extractJsonStr(resp, "error");
  server.send(400, "text/html", "<h3>Loi HTTP " + String(httpCode) + ": " + err + "</h3><a href='/'>Quay lai</a>");
}

void handleSaveWifi() {
  strlcpy(cfg.ssid, server.arg("ssid").c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, server.arg("pass").c_str(), sizeof(cfg.pass));
  strlcpy(cfg.ssid2, server.arg("ssid2").c_str(), sizeof(cfg.ssid2));
  strlcpy(cfg.pass2, server.arg("pass2").c_str(), sizeof(cfg.pass2));
  strlcpy(cfg.ssid3, server.arg("ssid3").c_str(), sizeof(cfg.ssid3));
  strlcpy(cfg.pass3, server.arg("pass3").c_str(), sizeof(cfg.pass3));
  saveConfig();
  server.send(200, "text/html", "<h3>Da luu Wi-Fi! Dang khoi dong lai de ket noi...</h3>");
  delay(800);
  ESP.restart();
}

void handleSaveMqtt() {
  strlcpy(cfg.host, server.arg("host").c_str(), sizeof(cfg.host));
  strlcpy(cfg.serial, server.arg("serial").c_str(), sizeof(cfg.serial));
  strlcpy(cfg.user, server.arg("user").c_str(), sizeof(cfg.user));
  strlcpy(cfg.token, server.arg("token").c_str(), sizeof(cfg.token));
  saveConfig();
  server.send(200, "text/html", "<h3>Da luu MQTT! Dang khoi dong lai...</h3>");
  delay(800);
  ESP.restart();
}

void startWebRoutes() {
  if (portalActive) return;
  server.on("/", handleRoot);
  server.on("/savewifi", HTTP_POST, handleSaveWifi);
  server.on("/savemqtt", HTTP_POST, handleSaveMqtt);
  server.on("/cloudlogin", HTTP_POST, handleCloudLogin);
  server.on("/debug", handleDebug);
  httpUpdater.setup(&server, "/update");
  server.begin();
  portalActive = true;
}

void startAPMode(bool keepSta = false) {
  if (apMode) return;
  apMode = true;
  if (!keepSta) {
    WiFi.disconnect(true);
    delay(50);
  }
  WiFi.mode(keepSta ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAP("HU061-Bambu");
  startWebRoutes();
  drawStatusScreen();
}

// --- Minimal Streaming MQTT 3.1.1 over BearSSL ---
size_t writeVarInt(uint8_t* buf, uint32_t len) {
  size_t i = 0;
  do {
    uint8_t b = len % 128;
    len /= 128;
    if (len > 0) b |= 0x80;
    buf[i++] = b;
  } while (len > 0);
  return i;
}

void writeStr(uint8_t* buf, size_t& pos, const char* s) {
  uint16_t l = strlen(s);
  buf[pos++] = l >> 8;
  buf[pos++] = l & 0xFF;
  memcpy(buf + pos, s, l);
  pos += l;
}

bool readByteTimeout(uint8_t& out, uint32_t timeoutMs = 2000) {
  unsigned long start = millis();
  while (!tls.available()) {
    if (!tls.connected() || millis() - start > timeoutMs) return false;
    yield();
  }
  int c = tls.read();
  if (c < 0) return false;
  out = (uint8_t)c;
  return true;
}

bool mqttConnect() {
  tls.stop();
  tls.setInsecure();
  tls.setBufferSizes(4096, 512);
  IPAddress rip;
  if (!WiFi.hostByName(cfg.host, rip)) {
    logDbg(String("DNS fail: ") + cfg.host);
    return false;
  }
  logDbg("Connecting " + rip.toString() + ":8883 heap=" + String(ESP.getFreeHeap()));
  if (!tls.connect(cfg.host, 8883)) {
    char err[64];
    int code = tls.getLastSSLError(err, sizeof(err));
    logDbg("TLS fail (" + String(code) + "): " + String(err));
    return false;
  }

  uint8_t pkt[768];
  size_t p = 0;
  // Variable header: MQTT 3.1.1
  pkt[p++] = 0x00; pkt[p++] = 0x04;
  pkt[p++] = 'M'; pkt[p++] = 'Q'; pkt[p++] = 'T'; pkt[p++] = 'T';
  pkt[p++] = 0x04; // level 4
  pkt[p++] = 0xC2; // user + pass + clean session
  pkt[p++] = 0x00; pkt[p++] = 60; // keepalive 60s

  char cid[24];
  snprintf(cid, sizeof(cid), "hu061_%06x", ESP.getChipId());
  writeStr(pkt, p, cid);
  writeStr(pkt, p, cfg.user);
  writeStr(pkt, p, cfg.token);

  uint8_t hdr[5];
  hdr[0] = 0x10;
  size_t hl = 1 + writeVarInt(hdr + 1, p);
  tls.write(hdr, hl);
  tls.write(pkt, p);

  uint8_t resp[4];
  for (int i = 0; i < 4; i++) {
    if (!readByteTimeout(resp[i], 4000)) { tls.stop(); return false; }
  }
  if (resp[0] != 0x20 || resp[3] != 0x00) {
    logDbg("MQTT CONNACK err: " + String(resp[3]));
    tls.stop();
    return false;
  }
  logDbg("MQTT connected & subscribed");

  // Subscribe to device/<serial>/report
  char topic[64];
  snprintf(topic, sizeof(topic), "device/%s/report", cfg.serial);
  p = 0;
  pkt[p++] = 0x00; pkt[p++] = 0x01; // packet id
  writeStr(pkt, p, topic);
  pkt[p++] = 0x00; // QoS 0
  hdr[0] = 0x82;
  hl = 1 + writeVarInt(hdr + 1, p);
  tls.write(hdr, hl);
  tls.write(pkt, p);
  return true;
}

void mqttPublishPushAll() {
  if (!tls.connected()) return;
  char topic[64];
  snprintf(topic, sizeof(topic), "device/%s/request", cfg.serial);
  const char* payload = "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\"}}";
  uint8_t pkt[160];
  size_t p = 0;
  writeStr(pkt, p, topic);
  size_t pl = strlen(payload);
  memcpy(pkt + p, payload, pl);
  p += pl;

  uint8_t hdr[5];
  hdr[0] = 0x30;
  size_t hl = 1 + writeVarInt(hdr + 1, p);
  tls.write(hdr, hl);
  tls.write(pkt, p);
}

void applyJsonField(const char* key, const char* val) {
  if (strcmp(key, "gcode_state") == 0) {
    strlcpy(st.gcodeState, val, sizeof(st.gcodeState));
  } else if (strcmp(key, "subtask_name") == 0) {
    strlcpy(st.filename, val, sizeof(st.filename));
  } else if (strcmp(key, "wifi_signal") == 0) {
    strlcpy(st.printerWifi, val, sizeof(st.printerWifi));
  } else if (strcmp(key, "mc_percent") == 0) {
    st.percent = atoi(val);
  } else if (strcmp(key, "mc_remaining_time") == 0) {
    st.remainingMin = atoi(val);
  } else if (strcmp(key, "layer_num") == 0) {
    st.layer = atoi(val);
  } else if (strcmp(key, "total_layer_num") == 0) {
    st.totalLayers = atoi(val);
  } else if (strcmp(key, "nozzle_temper") == 0) {
    st.nozzleTemp = (int)atof(val);
  } else if (strcmp(key, "nozzle_target_temper") == 0) {
    st.nozzleTarget = (int)atof(val);
  } else if (strcmp(key, "bed_temper") == 0) {
    st.bedTemp = (int)atof(val);
  } else if (strcmp(key, "bed_target_temper") == 0) {
    st.bedTarget = (int)atof(val);
  } else if (strcmp(key, "spd_mag") == 0) {
    st.spdMag = atoi(val);
  } else if (strcmp(key, "spd_lvl") == 0) {
    st.spdLvl = atoi(val);
  } else if (strcmp(key, "print_error") == 0) {
    st.printError = (uint32_t)strtoul(val, nullptr, 10);
  }
}

// Stream-parse a single MQTT PUBLISH payload without allocating large buffers
void streamParseJson(uint32_t remBytes) {
  enum State { IDLE, IN_KEY, AFTER_KEY, IN_STR_VAL, IN_NUM_VAL } ps = IDLE;
  char key[28];
  char val[24];
  uint8_t ki = 0, vi = 0;
  bool esc = false;

  while (remBytes > 0) {
    uint8_t b;
    if (!readByteTimeout(b, 2000)) break;
    remBytes--;
    if ((remBytes & 0xFF) == 0) yield();

    char c = (char)b;
    switch (ps) {
      case IDLE:
        if (c == '"') { ki = 0; ps = IN_KEY; }
        break;
      case IN_KEY:
        if (esc) { esc = false; break; }
        if (c == '\\') { esc = true; break; }
        if (c == '"') {
          key[ki] = '\0';
          ps = AFTER_KEY;
        } else if (ki < sizeof(key) - 1) {
          key[ki++] = c;
        }
        break;
      case AFTER_KEY:
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        if (c == ':') break;
        if (c == '"') {
          vi = 0; ps = IN_STR_VAL;
        } else if ((c >= '0' && c <= '9') || c == '-') {
          vi = 0; val[vi++] = c; ps = IN_NUM_VAL;
        } else {
          ps = IDLE;
        }
        break;
      case IN_STR_VAL:
        if (esc) { esc = false; break; }
        if (c == '\\') { esc = true; break; }
        if (c == '"') {
          val[vi] = '\0';
          applyJsonField(key, val);
          ps = IDLE;
        } else if (vi < sizeof(val) - 1) {
          val[vi++] = c;
        }
        break;
      case IN_NUM_VAL:
        if ((c >= '0' && c <= '9') || c == '.' || c == '-') {
          if (vi < sizeof(val) - 1) val[vi++] = c;
        } else {
          val[vi] = '\0';
          applyJsonField(key, val);
          ps = IDLE;
          if (c == '"') { ki = 0; ps = IN_KEY; }
        }
        break;
    }
  }
  st.lastMsgMs = millis();
}

void pollMqtt() {
  if (!tls.connected()) {
    mqttConnected = false;
    return;
  }
  while (tls.available()) {
    uint8_t type;
    if (!readByteTimeout(type, 500)) break;

    uint32_t rem = 0, mult = 1;
    uint8_t enc;
    do {
      if (!readByteTimeout(enc, 500)) return;
      rem += (enc & 0x7F) * mult;
      mult *= 128;
    } while (enc & 0x80);

    if ((type & 0xF0) == 0x30) {
      // PUBLISH: skip topic + optional packetId (QoS > 0)
      if (rem < 2) return;
      uint8_t th, tl;
      if (!readByteTimeout(th, 500) || !readByteTimeout(tl, 500)) return;
      uint16_t tlen = (th << 8) | tl;
      rem -= 2;
      if (tlen > rem) return;
      for (uint16_t i = 0; i < tlen && rem > 0; i++) {
        uint8_t d;
        if (!readByteTimeout(d, 500)) return;
        rem--;
      }
      if ((type & 0x06) > 0 && rem >= 2) {
        uint8_t d;
        readByteTimeout(d, 500);
        readByteTimeout(d, 500);
        rem -= 2;
      }
      streamParseJson(rem);
      drawStatusScreen();
    } else {
      // Skip non-PUBLISH control packet payload (SUBACK, PINGRESP, etc.)
      while (rem > 0) {
        uint8_t d;
        if (!readByteTimeout(d, 500)) break;
        rem--;
      }
    }
  }
}

void setup() {
  Serial.begin(115200, SERIAL_8N1, SERIAL_TX_ONLY);
  Serial.println("\n[BOOT] HU-061 BambuMQTT starting");
  pinMode(BTN_PIN, INPUT_PULLUP);
  Wire.begin(OLED_SDA, OLED_SCL);
  display.init();
  forceApBoot = checkResetBehavior();
  drawBambuSplash();
  delay(2500);
  clearBootPending();
  loadConfig();

  // Force AP+STA on double-reset (or AP-only if no WiFi SSID saved yet)
  if (strlen(cfg.ssid) == 0 || digitalRead(BTN_PIN) == LOW) {
    startAPMode(false);
    return;
  }

  WiFi.mode(WIFI_STA);
  if (strlen(cfg.ssid) > 0) wifiMulti.addAP(cfg.ssid, cfg.pass);
  if (strlen(cfg.ssid2) > 0) wifiMulti.addAP(cfg.ssid2, cfg.pass2);
  if (strlen(cfg.ssid3) > 0) wifiMulti.addAP(cfg.ssid3, cfg.pass3);
  wifiMulti.run();
  startWebRoutes();
  bootMs = millis();
  mqttFailStartMs = millis();
  if (forceApBoot) {
    startAPMode(true);
  }
  drawStatusScreen();
}

void loop() {
  if (portalActive) {
    server.handleClient();
  }
  if (apMode && WiFi.getMode() == WIFI_AP) {
    return;
  }

  // Hold KEY1 for 3s at any time -> enter setup portal
  static unsigned long btnDownMs = 0;
  if (digitalRead(BTN_PIN) == LOW) {
    if (btnDownMs == 0) btnDownMs = millis();
    else if (millis() - btnDownMs > 3000) {
      startAPMode(false);
      return;
    }
  } else {
    btnDownMs = 0;
  }

  if (WiFi.status() != WL_CONNECTED) {
    mqttConnected = false;
    static unsigned long lastWifiScanMs = 0;
    if (!apMode && millis() - lastWifiScanMs > 6000) {
      lastWifiScanMs = millis();
      wifiMulti.run(1500);
    }
    if (!apMode && millis() - bootMs > 20000) {
      startAPMode(false);
      return;
    }
    if (millis() - lastDrawMs > 1000) {
      lastDrawMs = millis();
      drawStatusScreen();
    }
    return;
  }

  if (!mqttConnected) {
    bool hasMqttCfg = (strlen(cfg.host) > 0 && strlen(cfg.serial) > 0 && strlen(cfg.token) > 0);
    if (!hasMqttCfg) {
      if (!apMode) startAPMode(true);
      return;
    }
    if (!apMode && millis() - mqttFailStartMs > 15000) {
      startAPMode(true);
      return;
    }
    if (apMode) {
      return;
    }
    if (millis() - lastReconnectMs > 5000) {
      lastReconnectMs = millis();
      drawStatusScreen();
      if (mqttConnect()) {
        mqttConnected = true;
        if (apMode) {
          apMode = false;
          WiFi.softAPdisconnect(true);
          WiFi.mode(WIFI_STA);
        }
        lastPingMs = millis();
        lastPushAllMs = millis();
        mqttPublishPushAll();
        drawStatusScreen();
      }
    }
    return;
  }

  mqttFailStartMs = millis();
  pollMqtt();

  if (millis() - lastPingMs > 25000) {
    lastPingMs = millis();
    uint8_t ping[2] = {0xC0, 0x00};
    tls.write(ping, 2);
  }

  if (millis() - lastPushAllMs > 60000) {
    lastPushAllMs = millis();
    mqttPublishPushAll();
  }

  if (millis() - lastDrawMs > 1000) {
    lastDrawMs = millis();
    drawStatusScreen();
  }
}
