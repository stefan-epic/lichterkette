// Lichterkette, die auf Nachrichten über ntfy.sh reagiert – mit Updates über GitHub (firmware.bin im Repo)
// Board: "ESP32 Dev Module", Partition Scheme: "Minimal SPIFFS (1.9MB APP with OTA)"
// Bibliothek: FastLED

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <Preferences.h>
#include <FastLED.h>

// ---------- Einstellungen ----------
#define VERSION "8"

// firmware.bin im main-Branch des Repos (GitHub cached diese URL bis zu 5 Minuten)
const char* FIRMWARE_URL = "https://raw.githubusercontent.com/stefan-epic/lichterkette/main/firmware.bin";

#define LED_PIN       16
#define NUM_LEDS      100
#define COLOR_ORDER   RGB
#define BRIGHTNESS    120     // 0-255
#define MAX_MILLIAMPS 1500    // zum Testen an PC-USB: 400

CRGB leds[NUM_LEDS];
WiFiMulti wifiMulti;
WiFiClientSecure client;
String topic;                
unsigned long lastData = 0; 


void idle() { 
  fill_solid(leds, NUM_LEDS, CRGB(255, 120, 40));
  nscale8(leds, NUM_LEDS, 60);
  FastLED.show();
}

void pulse(CRGB c, int times) { 
  for (int t = 0; t < times; t++) {
    for (int b = 0; b <= 255; b += 5) { fill_solid(leds, NUM_LEDS, c); nscale8(leds, NUM_LEDS, b); FastLED.show(); delay(6); }
    for (int b = 255; b >= 0; b -= 5) { fill_solid(leds, NUM_LEDS, c); nscale8(leds, NUM_LEDS, b); FastLED.show(); delay(6); }
  }
}

void wave(CRGB c) {
  for (int i = 0; i < NUM_LEDS + 20; i++) {
    fadeToBlackBy(leds, NUM_LEDS, 40);
    if (i < NUM_LEDS) leds[i] = c;
    FastLED.show();
    delay(15);
  }
}

void sparkle(int ms) {
  unsigned long end = millis() + ms;
  while (millis() < end) {
    fadeToBlackBy(leds, NUM_LEDS, 30);
    leds[random(NUM_LEDS)] = CHSV(random8(), 200, 255);
    FastLED.show();
    delay(20);
  }
}


void report(String text) {
  Serial.println(text);
  WiFiClientSecure c;
  c.setInsecure();
  HTTPClient http;
  if (http.begin(c, "https://ntfy.sh/" + topic + "-status")) {
    http.POST(text);
    http.end();
  }
}

// ---------- Update von GitHub ----------
void updateFailed(String why) {
  Update.abort();
  report("Update fehlgeschlagen: " + why);
  pulse(CRGB::Orange, 2);
}

// Lädt die Firmware ab Byte 'from' (bei Abbruch wird dort weitergemacht).
// Gibt die neue Anzahl geschriebener Bytes zurück, -1 bei einem Fehler, bei dem Weitermachen nichts bringt.
int downloadPart(int from, int &total) {
  WiFiClientSecure c;
  c.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  if (!http.begin(c, FIRMWARE_URL)) return from;
  if (from > 0) http.addHeader("Range", "bytes=" + String(from) + "-");
  int code = http.GET();
  if (!((code == 200 && from == 0) || (code == 206 && from > 0))) {
    Serial.printf("Update: HTTP %d\n", code);
    http.end();
    return from;
  }
  if (from == 0) {
    total = http.getSize();
    if (total <= 0 || !Update.begin(total)) { http.end(); return -1; }
  }

  WiFiClient* s = http.getStreamPtr();
  uint8_t buf[1024];
  int done = from;
  unsigned long last = millis();
  while (done < total && millis() - last < 5000) {   // 5 s ohne Daten = neu verbinden
    int n = s->available();
    if (n <= 0) {
      if (!s->connected()) break;
      delay(1);
      continue;
    }
    n = s->read(buf, min(n, (int)sizeof(buf)));
    if (n <= 0) continue;
    if (Update.write(buf, n) != (size_t)n) { http.end(); return -1; }
    done += n;
    last = millis();
    if (done / 102400 != (done - n) / 102400) Serial.printf("Update: %d / %d Bytes\n", done, total);
  }
  if (done < total) {
    char err[100];
    c.lastError(err, sizeof(err));
    Serial.printf("Update: Unterbrechung bei %d Bytes (verbunden: %d, TLS: %s, Heap: %u)\n",
                  done, (int)s->connected(), err, ESP.getFreeHeap());
  }
  http.end();
  return done;
}

void doUpdate() {
  client.stop();
  report("Update startet (aktuell Version " VERSION ")");
  fill_solid(leds, NUM_LEDS, CRGB::Blue);   // während des Updates: schwach blau
  nscale8(leds, NUM_LEDS, 40);
  FastLED.show();
  WiFi.setSleep(false);                     // WLAN-Stromsparmodus aus, macht Downloads stabiler

  int total = 0, done = 0, tries = 0;
  while (tries < 40 && (total == 0 || done < total)) {
    tries++;
    int r = downloadPart(done, total);
    if (r < 0) { WiFi.setSleep(true); updateFailed(Update.errorString()); return; }
    done = r;
    if (total == 0 || done < total) delay(1000);
  }
  WiFi.setSleep(true);

  if (total == 0 || done < total) { updateFailed(String(done) + "/" + String(total) + " Bytes nach " + String(tries) + " Versuchen"); return; }
  if (!Update.end()) { updateFailed(Update.errorString()); return; }
  report("Update ok (" + String(total) + " Bytes, " + String(tries) + " Verbindung(en)), starte neu");
  delay(500);
  ESP.restart();
}

// ---------- Befehle ----------
void handle(String msg) {
  msg.trim();
  msg.toLowerCase();
  Serial.println("Nachricht: " + msg);
  if      (msg == "update")   { doUpdate(); return; }
  else if (msg == "stefan")   pulse(CRGB(255, 20, 80), 3);   
  else if (msg == "herz")     pulse(CRGB::Red, 5);          
  else if (msg == "whatsapp") wave(CRGB::Green);             
  else if (msg == "party")    sparkle(5000);
  else                        wave(CRGB::White);  
  idle();
}

// ---------- Netzwerk ----------
void loadSecrets() {
  Preferences prefs;
  prefs.begin("lichterkette", true);
  String s1 = prefs.getString("wifi1_ssid", ""), p1 = prefs.getString("wifi1_pass", "");
  String s2 = prefs.getString("wifi2_ssid", ""), p2 = prefs.getString("wifi2_pass", "");
  topic = prefs.getString("topic", "");
  prefs.end();

  if (topic == "" || s1 == "") {
    Serial.println("Keine Zugangsdaten gespeichert! Erst setup_secrets.ino hochladen.");
    while (true) { pulse(CRGB::Red, 1); delay(1000); }
  }
  wifiMulti.addAP(s1.c_str(), p1.c_str());
  if (s2 != "") wifiMulti.addAP(s2.c_str(), p2.c_str());
}

void connectWiFi() {
  Serial.print("Verbinde WLAN");
  while (wifiMulti.run() != WL_CONNECTED) { Serial.print("."); delay(500); }
  Serial.println(" ok: " + WiFi.SSID());
}

bool connectNtfy() {
  Serial.println("Verbinde ntfy.sh ...");
  client.setInsecure();
  if (!client.connect("ntfy.sh", 443)) {
    char err[120];
    client.lastError(err, sizeof(err));
    Serial.println(String("ntfy: Verbindung fehlgeschlagen: ") + err);
    return false;
  }

  client.print("GET /" + topic + "/raw HTTP/1.0\r\nHost: ntfy.sh\r\n\r\n");

  unsigned long t = millis();
  while (!client.available() && millis() - t < 5000) delay(10);
  String status = client.readStringUntil('\n');
  if (status.indexOf("200") < 0) { Serial.println("ntfy: " + status); client.stop(); return false; }
  while (client.connected()) {       // restliche Header überspringen
    if (client.readStringUntil('\n') == "\r") break;
  }
  lastData = millis();
  Serial.println("ntfy ok, warte auf Nachrichten");
  return true;
}

void setup() {
  Serial.begin(115200);
  FastLED.addLeds<WS2812B, LED_PIN, COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setMaxPowerInVoltsAndMilliamps(5, MAX_MILLIAMPS);
  FastLED.setBrightness(BRIGHTNESS);
  idle();
  loadSecrets();
  connectWiFi();
  wave(CRGB::Blue);
  idle();
  report(String("online, Version " VERSION ", WLAN ") + WiFi.SSID());
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { client.stop(); connectWiFi(); }


  if (client.connected() && millis() - lastData > 120000) { Serial.println("ntfy: Timeout"); client.stop(); }

  if (!client.connected() && !connectNtfy()) { delay(5000); return; }

  while (client.available()) {
    String line = client.readStringUntil('\n');
    lastData = millis();
    line.trim();
    if (line.length() > 0) handle(line); 
  }
  delay(20);
}
