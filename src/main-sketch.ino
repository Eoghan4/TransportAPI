#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <vector>
#include <algorithm>

// ---------- USER CONFIG ----------
const char* WIFI_SSID = "SSID";
const char* WIFI_PASS = "Password";
String TARGET_STATION = "";

uint8_t  BRIGHTNESS  = 80;
uint32_t SCROLL_MS   = 40;
uint32_t REFRESH_MS  = 20000;

// ---------- DISPLAY ----------
HUB75_I2S_CFG mxconfig(64, 32, 1);
MatrixPanel_I2S_DMA* display;

uint16_t COLOR_ORANGE;

const int Y_HEADER = 1;
const int Y_LINE1  = 12;
const int Y_LINE2  = 24;
const int SCREEN_W = 64;

String  line1 = "", line2 = "";
int16_t line1W = 0, line2W = 0;
int     scrollX = SCREEN_W;

unsigned long lastFetch  = 0;
unsigned long lastScroll = 0;
unsigned long lastFetchTime = 0; // wall-clock of last successful fetch (for UI)

// ---------- INTER-TASK STATE ----------
// Written by fetchTask (core 0), read by loop (core 1).
// volatile bool is sufficient for single-bool flags on Xtensa; String objects
// are only touched after newLinesReady is observed true (acts as a barrier).
volatile bool fetchInProgress = false;
volatile bool newLinesReady   = false;
String pendingLine1 = "";
String pendingLine2 = "";

// Spinlock protecting TARGET_STATION (String, heap-managed, unsafe across cores)
portMUX_TYPE stationMux = portMUX_INITIALIZER_UNLOCKED;

std::vector<String> stationNames;
AsyncWebServer server(80);

// ---------- PIN MAP ----------
void setCustomPins() {
  mxconfig.gpio.r1 = 25; mxconfig.gpio.g1 = 26; mxconfig.gpio.b1 = 27;
  mxconfig.gpio.r2 = 14; mxconfig.gpio.g2 = 21; mxconfig.gpio.b2 = 13;
  mxconfig.gpio.a  = 23; mxconfig.gpio.b  = 19;
  mxconfig.gpio.c  = 5;  mxconfig.gpio.d  = 17;
  mxconfig.gpio.clk = 16;
  mxconfig.gpio.lat = 4;
  mxconfig.gpio.oe  = 22;
}

// ---------- DISPLAY HELPERS ----------
void measureLine(const String& s, int16_t& w) {
  int16_t x1, y1; uint16_t w16, h16;
  display->getTextBounds((char*)s.c_str(), 0, 0, &x1, &y1, &w16, &h16);
  w = (int16_t)w16;
}

void setLines(const String& l1, const String& l2) {
  line1 = l1; line2 = l2;
  measureLine(line1, line1W);
  measureLine(line2, line2W);
  scrollX = SCREEN_W;
}

void drawFrame() {
  display->fillScreen(0);
  display->setTextWrap(false);
  display->setTextSize(1);
  display->setTextColor(COLOR_ORANGE);

  portENTER_CRITICAL(&stationMux);
  String station = TARGET_STATION;
  portEXIT_CRITICAL(&stationMux);

  display->setCursor(1, Y_HEADER);
  display->print(station);

  bool s1 = (line1W > SCREEN_W);
  bool s2 = (line2W > SCREEN_W);
  display->setCursor(s1 ? scrollX : 1, Y_LINE1); display->print(line1);
  display->setCursor(s2 ? scrollX : 1, Y_LINE2); display->print(line2);
}

void tickScroll() {
  unsigned long now = millis();
  if (now - lastScroll < SCROLL_MS) return;
  lastScroll = now;
  if (line1W <= SCREEN_W && line2W <= SCREEN_W) return;
  scrollX--;
  int16_t maxW = (line1W > line2W) ? line1W : line2W;
  if (scrollX < -maxW) scrollX = SCREEN_W;
}

// ---------- NETWORK ----------
static String urlEncodeSpacesLower(const String& s) {
  String o = s;
  o.toLowerCase();
  o.replace(" ", "%20");
  return o;
}

bool fetchStationJson(const String& stationLowerPath, JsonDocument& doc) {
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  String url = "https://api.irishtnt.com/stations/name/" + stationLowerPath + "/90";
  if (!http.begin(client, url)) return false;
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  int code = http.POST((uint8_t*)nullptr, 0);
  if (code != 200) { http.end(); return false; }

  WiFiClient* stream = http.getStreamPtr();
  String payload; payload.reserve(4096);
  uint32_t start = millis();
  while (http.connected() && (millis() - start) < 4000) {
    while (stream->available()) payload += (char)stream->read();
    if (!stream->available()) delay(3);
  }
  http.end();

  if (payload.isEmpty()) return false;
  DeserializationError err = deserializeJson(doc, payload);
  return !err;
}

bool fetchStationList() {
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, "https://api.irishtnt.com/stations/")) return false;
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  int code = http.POST((uint8_t*)nullptr, 0);
  if (code != 200) { http.end(); return false; }

  int contentLen = http.getSize();
  WiFiClient* stream = http.getStreamPtr();
  String payload; payload.reserve(contentLen > 0 && contentLen < 70000 ? contentLen : 30000);
  uint32_t start = millis();
  while (http.connected() && (millis() - start) < 6000) {
    while (stream->available()) payload += (char)stream->read();
    if (contentLen > 0 && (int)payload.length() >= contentLen) break;
    if (!stream->available()) delay(4);
  }
  http.end();
  if (payload.isEmpty()) return false;

  bool rootIsArray = payload.startsWith("[");
  DynamicJsonDocument doc((payload.length() + 2048) > 65536 ? 65536 : (payload.length() + 2048));
  DeserializationError err = deserializeJson(doc, payload);

  stationNames.clear();
  if (!err) {
    JsonArray arr;
    if (rootIsArray && doc.is<JsonArray>()) {
      arr = doc.as<JsonArray>();
    } else if (doc.is<JsonObject>() && doc["stations"].is<JsonArray>()) {
      arr = doc["stations"].as<JsonArray>();
    }
    if (!arr.isNull()) {
      for (JsonObject st : arr) {
        const char* name = st["name"];
        if (name && *name) stationNames.push_back(String(name));
      }
    }
  }

  // Fallback: manual string scan
  if (stationNames.empty()) {
    const char* key = "\"name\""; size_t klen = 6;
    int idx = 0, safety = 0;
    while ((idx = payload.indexOf(key, idx)) != -1 && safety < 3000) {
      safety++;
      int colon = payload.indexOf(':', idx + klen); if (colon == -1) break;
      int q1 = payload.indexOf('"', colon + 1);     if (q1 == -1) break;
      int q2 = q1 + 1;
      while (q2 < (int)payload.length()) {
        if (payload.charAt(q2) == '"' && payload.charAt(q2-1) != '\\') break;
        q2++;
      }
      if (q2 >= (int)payload.length()) break;
      String name = payload.substring(q1 + 1, q2);
      if (name.length() > 0) stationNames.push_back(name);
      idx = q2 + 1;
    }
  }

  Serial.print("[stations] Loaded: "); Serial.println(stationNames.size());
  return !stationNames.empty();
}

// ---------- TRAIN DATA ----------
String normalizeDirection(const String& dir) {
  if (dir.startsWith("To ")) return dir.substring(3);
  return dir;
}

static String htmlEscape(const String& s) {
  String o = s;
  o.replace("&", "&amp;");
  o.replace("'", "&#39;");
  o.replace("<", "&lt;");
  o.replace(">", "&gt;");
  return o;
}

void updateLinesFromJson(const JsonDocument& doc) {
  JsonObjectConst station = doc["station"].as<JsonObjectConst>();
  JsonArrayConst  trains  = station["trains"].as<JsonArrayConst>();

  if (station.isNull() || trains.isNull() || trains.size() == 0) {
    pendingLine1 = "No trains"; pendingLine2 = "";
    newLinesReady = true; return;
  }

  portENTER_CRITICAL(&stationMux);
  String tgt = TARGET_STATION;
  portEXIT_CRITICAL(&stationMux);

  struct TrainPick { String dir, dest; int due; };
  std::vector<TrainPick> picks;

  for (JsonObjectConst t : trains) {
    const char* destC = t["destination"] | "";
    const char* dirC  = t["direction"]   | "";
    if (!destC || !dirC) continue;
    if (String(destC).equalsIgnoreCase(tgt)) continue; // skip terminators

    String normDir = normalizeDirection(String(dirC));
    int due = max(0, atoi(t["dueIn"] | "0") + atoi(t["late"] | "0"));

    bool found = false;
    for (auto& pk : picks) {
      if (pk.dir == normDir) {
        if (due < pk.due) { pk.due = due; pk.dest = String(destC); }
        found = true; break;
      }
    }
    if (!found) picks.push_back({normDir, String(destC), due});
  }

  if (picks.empty()) {
    pendingLine1 = "No services"; pendingLine2 = "";
  } else {
    std::sort(picks.begin(), picks.end(), [](const TrainPick& a, const TrainPick& b){ return a.due < b.due; });
    pendingLine1 = picks[0].dest + "  " + String(picks[0].due) + " min";
    pendingLine2 = picks.size() > 1 ? picks[1].dest + "  " + String(picks[1].due) + " min" : "";
  }
  newLinesReady = true;
}

// ---------- WEB PAGE ----------
String buildPage() {
  portENTER_CRITICAL(&stationMux);
  String currentStation = TARGET_STATION;
  portEXIT_CRITICAL(&stationMux);

  unsigned long secAgo = lastFetchTime > 0 ? (millis() - lastFetchTime) / 1000 : 0;

  String html = R"(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NextTrain</title>
<style>
  *{box-sizing:border-box;margin:0;padding:0}
  body{background:#0d0d0d;color:#e0e0e0;font-family:'Courier
New',monospace;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:16px}
  .card{background:#1a1a1a;border:1px solid #ff8c00;border-radius:8px;padding:24px;width:100%;max-width:420px}
  h1{color:#ff8c00;font-size:1.4rem;letter-spacing:2px;margin-bottom:4px}
  .divider{border:none;border-top:1px solid #ff8c00;margin:12px 0 20px}
  .status{font-size:0.75rem;color:#888;margin-bottom:20px}
  .status span{color:#ff8c00}
  label{display:block;font-size:0.75rem;color:#aaa;letter-spacing:1px;text-transform:uppercase;margin-bottom:6px}
  select{width:100%;background:#0d0d0d;color:#e0e0e0;border:1px solid
#444;border-radius:4px;padding:10px;font-family:'Courier
New',monospace;font-size:1rem;margin-bottom:20px;appearance:none;cursor:pointer}
  select:focus{outline:none;border-color:#ff8c00}
  .slider-row{display:flex;align-items:center;gap:10px;margin-bottom:20px}
  .slider-row input[type=range]{flex:1;accent-color:#ff8c00;cursor:pointer}
  .slider-val{color:#ff8c00;min-width:36px;text-align:right;font-size:0.9rem}
  .btn{display:block;width:100%;padding:12px;background:#ff8c00;color:#0d0d0d;font-family:'Courier
New',monospace;font-size:1rem;font-weight:bold;letter-spacing:2px;border:none;border-radius:4px;cursor:pointer;text-al
ign:center;text-decoration:none;margin-bottom:10px}
  .btn:hover{background:#ffa533}
  .btn-secondary{background:transparent;color:#ff8c00;border:1px solid #ff8c00}
  .btn-secondary:hover{background:#ff8c0022}
</style>
</head>
<body>
<div class="card">
  <h1>&#x1F686; NextTrain</h1>
  <hr class="divider">
  <div class="status">Displaying: <span id="cur">)";
  html += htmlEscape(currentStation.length() > 0 ? currentStation : "none");
  html += R"(</span> &mdash; last fetch: <span id="ago">)";
  html += String(secAgo);
  html += R"(s ago</span></div>
  <form action="/set" method="GET">
    <label>Station</label>
    <select name="station">)";

  for (auto& n : stationNames) {
    String esc = htmlEscape(n);
    html += "<option value='" + esc + "'";
    if (n == currentStation) html += " selected";
    html += ">" + esc + "</option>";
  }

  html += R"(</select>
    <label>Brightness</label>
    <div class="slider-row">
      <input type="range" min="0" max="255" name="brightness" value=")";
  html += String(BRIGHTNESS);
  html += R"(" oninput="document.getElementById('bv').textContent=this.value">
      <span class="slider-val" id="bv">)";
  html += String(BRIGHTNESS);
  html += R"(</span>
    </div>
    <label>Scroll Speed (lower = faster)</label>
    <div class="slider-row">
      <input type="range" min="10" max="150" name="scroll_ms" value=")";
  html += String(SCROLL_MS);
  html += R"(" oninput="document.getElementById('sv').textContent=this.value+'ms'">
      <span class="slider-val" id="sv">)";
  html += String(SCROLL_MS);
  html += R"(ms</span>
    </div>
    <label>Refresh Interval</label>
    <div class="slider-row">
      <input type="range" min="5" max="120" name="refresh_s" value=")";
  html += String(REFRESH_MS / 1000);
  html += R"(" oninput="document.getElementById('rv').textContent=this.value+'s'">
      <span class="slider-val" id="rv">)";
  html += String(REFRESH_MS / 1000);
  html += R"(s</span>
    </div>
    <button class="btn" type="submit">APPLY SETTINGS</button>
  </form>
  <a class="btn btn-secondary" href="/refresh">FORCE REFRESH</a>
</div>
<script>
  var fetchedAt = Date.now() - )";
  html += String(secAgo * 1000);
  html += R"(;
  setInterval(function(){
    var s = Math.floor((Date.now()-fetchedAt)/1000);
    document.getElementById('ago').textContent = s+'s ago';
  }, 1000);
</script>
</body>
</html>)";
  return html;
}

// ---------- SETUP ----------
void setup() {
  Serial.begin(115200);
  setCustomPins();

  display = new MatrixPanel_I2S_DMA(mxconfig);
  display->begin();
  display->setBrightness8(BRIGHTNESS);
  COLOR_ORANGE = display->color565(255, 140, 0);

  setLines("Matrix OK", "WiFi...");
  drawFrame();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(200);

  if (WiFi.status() != WL_CONNECTED) {
    setLines("WiFi FAIL", "");
  } else {
    setLines("WiFi OK", WiFi.localIP().toString());
  }
  drawFrame();

  if (WiFi.status() == WL_CONNECTED) {
    if (!fetchStationList() && stationNames.empty()) {
      stationNames.push_back("(no stations)");
    }
  }

  // --- Web server routes ---

  server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
    req->send(200, "text/html", buildPage());
  });

  server.on("/set", HTTP_GET, [](AsyncWebServerRequest* req) {
    if (req->hasParam("brightness")) {
      int v = req->getParam("brightness")->value().toInt();
      BRIGHTNESS = (uint8_t)constrain(v, 0, 255);
      display->setBrightness8(BRIGHTNESS);
    }
    if (req->hasParam("scroll_ms")) {
      int v = req->getParam("scroll_ms")->value().toInt();
      SCROLL_MS = (uint32_t)constrain(v, 10, 150);
    }
    if (req->hasParam("refresh_s")) {
      int v = req->getParam("refresh_s")->value().toInt();
      REFRESH_MS = (uint32_t)constrain(v, 5, 120) * 1000;
    }
    if (req->hasParam("station")) {
      String newStation = req->getParam("station")->value();
      portENTER_CRITICAL(&stationMux);
      TARGET_STATION = newStation;
      portEXIT_CRITICAL(&stationMux);
      // Show loading state and trigger immediate fetch
      pendingLine1 = "Loading..."; pendingLine2 = ""; newLinesReady = true;
      lastFetch = millis() - REFRESH_MS;
    }
    req->redirect("/");
  });

  // Force re-fetch train data for current station
  server.on("/refresh", HTTP_GET, [](AsyncWebServerRequest* req) {
    pendingLine1 = "Loading..."; pendingLine2 = ""; newLinesReady = true;
    lastFetch = millis() - REFRESH_MS;
    req->redirect("/");
  });

  server.begin();

  // Trigger first fetch immediately
  lastFetch = millis() - REFRESH_MS;
  lastScroll = millis();

  xTaskCreatePinnedToCore(fetchTask, "fetchTask", 8192, nullptr, 1, nullptr, 0);
}

// ---------- LOOP ----------
void loop() {
  unsigned long now = millis();

  if (now - lastFetch >= REFRESH_MS && WiFi.status() == WL_CONNECTED) {
    portENTER_CRITICAL(&stationMux);
    String station = TARGET_STATION;
    portEXIT_CRITICAL(&stationMux);
    if (!fetchInProgress && station.length() > 0 && station != "(no stations)") {
      fetchInProgress = true;
    }
    lastFetch = now;
  }

  if (newLinesReady) {
    newLinesReady = false;
    bool changed = false;
    if (pendingLine1 != line1) { line1 = pendingLine1; measureLine(line1, line1W); changed = true; }
    if (pendingLine2 != line2) { line2 = pendingLine2; measureLine(line2, line2W); changed = true; }
    if (changed) scrollX = SCREEN_W;
  }

  tickScroll();
  drawFrame();
  delay(10);
}

// ---------- FETCH TASK (core 0) ----------
void fetchTask(void*) {
  for (;;) {
    if (fetchInProgress) {
      if (WiFi.status() == WL_CONNECTED) {
        portENTER_CRITICAL(&stationMux);
        String station = TARGET_STATION;
        portEXIT_CRITICAL(&stationMux);

        if (station.length() > 0 && station != "(no stations)") {
          DynamicJsonDocument doc(20000);
          if (fetchStationJson(urlEncodeSpacesLower(station), doc)) {
            updateLinesFromJson(doc);
            lastFetchTime = millis();
          } else {
            pendingLine1 = "API ERR"; pendingLine2 = ""; newLinesReady = true;
          }
        }
      }
      fetchInProgress = false;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}