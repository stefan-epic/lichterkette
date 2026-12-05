// Lichterkette, die auf Nachrichten über ntfy.sh reagiert – mit Updates über GitHub (firmware.bin im Repo)
// Board: "ESP32 Dev Module", Partition Scheme: "Minimal SPIFFS (1.9MB APP with OTA)"
// Bibliothek: FastLED
// Alle Befehle: "hilfe" an das Topic schicken, Antwort kommt im Status-Topic.
// Normal-Modus: Zeitplan (morgens heller werden, abends an und immer dunkler, nachts dunkel); eigene Effekte bleiben bis "normal".

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <Preferences.h>
#include <FastLED.h>
#include <time.h>

// ---------- Einstellungen ----------
#define VERSION "11"

// firmware.bin im main-Branch des Repos (GitHub cached diese URL bis zu 5 Minuten)
const char* FIRMWARE_URL = "https://raw.githubusercontent.com/stefan-epic/lichterkette/main/firmware.bin";
const char* TZ_INFO = "CET-1CEST,M3.5.0,M10.5.0/3";   // Mitteleuropa inkl. Sommerzeit

#define LED_PIN       16
#define NUM_LEDS      100
#define COLOR_ORDER   RGB
#define MAX_MILLIAMPS 1500    // zum Testen an PC-USB: 400

CRGB leds[NUM_LEDS];
WiFiMulti wifiMulti;
WiFiClientSecure client;
String topic;
unsigned long lastData = 0;

const char* HILFE =
  "normal | aus | farbe <rot/gruen/blau/pink/lila/orange/gelb/weiss/tuerkis/warm/RRGGBB> [pulse|beat|zufall] | "
  "kerze | regenbogen | sterne | hell 0-100 | tagfarbe <farbe> | nachtfarbe <farbe> | morgen 06:00 08:00 | "
  "abend 16:30 24:00 | nachrichten an/aus | status | herz | stefan | whatsapp | party | gutenacht | update";

// ---------- Zustand (wird gespeichert und übersteht Stromausfälle) ----------
// normal  = Zeitplan: morgens langsam heller, abends an und immer dunkler, nachts komplett dunkel
// manuell = selbst gewählter Effekt, läuft dauerhaft bis "normal"
enum Effekt { E_AUS, E_FARBE, E_PULSE, E_BEAT, E_ZUFALL, E_KERZE, E_REGENBOGEN, E_STERNE, E_ANZAHL };
const char* EFFEKT_NAMEN[] = { "aus", "farbe", "pulse", "beat", "zufall", "kerze", "regenbogen", "sterne" };

// Tagesabschnitte im normalen Modus (vor den Funktionen definiert, wegen der automatischen Prototypen der Arduino IDE)
enum Zeitraum { P_UNBEKANNT, P_MORGEN, P_TAG, P_ABEND, P_NACHT };
const char* PHASE_NAMEN[] = { "uhrzeit unbekannt", "morgen", "tag (aus)", "abend", "nacht (aus)" };

#define AUTO_MAX     70      // % Helligkeit im normalen Modus (morgens voll, abends zu Beginn)
#define AUTO_MIN     10      // % am Ende des Abends
#define MORGEN_RAMPE 1800    // s: so lange wird es morgens langsam heller
#define ANIM_MIN     100     // Mindesthelligkeit (0-255) für Nachrichten-Animationen

#define CFG_VERSION 2
struct Config {
  uint8_t version;
  uint8_t manuell;                     // 0 = normal (Zeitplan), 1 = selbst gewählter Effekt
  uint8_t effekt;                      // nur im manuellen Modus
  uint8_t r, g, b;                     // Farbe im manuellen Modus
  uint8_t hell;                        // Helligkeit im manuellen Modus (%)
  uint8_t tagR, tagG, tagB;            // Farbe morgens (normaler Modus)
  uint8_t nachtR, nachtG, nachtB;      // Farbe abends (normaler Modus)
  int16_t morgenVon, morgenBis;        // Minuten seit Mitternacht
  int16_t abendVon, abendBis;
  uint8_t nachrichten;                 // Animationen bei Nachrichten an/aus
  int8_t  hellHeute;                   // "hell" im normalen Modus, gilt nur bis Mitternacht (-1 = automatisch)
  int16_t hellHeuteTag;                // Tag des Jahres, an dem hellHeute gesetzt wurde
};
Config cfg = { CFG_VERSION, 0, E_FARBE, 255, 20, 80, 50,
               255, 150, 70,  255, 100, 20,
               6 * 60, 8 * 60, 16 * 60 + 30, 0,
               1, -1, -1 };

void loadConfig() {
  Preferences p;
  p.begin("zustand", true);
  Config c;
  if (p.getBytesLength("cfg") == sizeof(c) && p.getBytes("cfg", &c, sizeof(c)) == sizeof(c) && c.version == CFG_VERSION) cfg = c;
  p.end();
  if (cfg.effekt >= E_ANZAHL) cfg.effekt = E_FARBE;
}

void saveConfig() {
  Preferences p;
  p.begin("zustand", false);
  p.putBytes("cfg", &cfg, sizeof(cfg));
  p.end();
}

// ---------- Uhrzeit und Zeitplan ----------
bool jetzt(long &sec, int &yday) {   // false, solange die Uhrzeit noch nicht aus dem Internet geholt wurde
  struct tm t;
  if (!getLocalTime(&t, 0)) return false;
  sec = t.tm_hour * 3600L + t.tm_min * 60 + t.tm_sec;
  yday = t.tm_yday;
  return true;
}

// Sekunden seit 'von' bzw. Länge eines Zeitfensters, beides auch über Mitternacht hinweg
long seit(long sec, int vonMin)      { return ((sec - vonMin * 60L) % 86400 + 86400) % 86400; }
long laenge(int vonMin, int bisMin)  { return ((bisMin - vonMin) * 60L % 86400 + 86400) % 86400; }

Zeitraum zeitraum(long &imFenster, long &fensterLaenge) {
  long sec; int yd;
  if (!jetzt(sec, yd)) return P_UNBEKANNT;
  long lm = laenge(cfg.morgenVon, cfg.morgenBis), dm = seit(sec, cfg.morgenVon);
  long la = laenge(cfg.abendVon, cfg.abendBis),   da = seit(sec, cfg.abendVon);
  if (dm < lm) { imFenster = dm; fensterLaenge = lm; return P_MORGEN; }
  if (da < la) { imFenster = da; fensterLaenge = la; return P_ABEND; }
  if (seit(sec, cfg.abendBis) < laenge(cfg.abendBis, cfg.morgenVon)) return P_NACHT;
  return P_TAG;
}

bool hellHeuteGilt() {
  long s; int yd;
  return cfg.hellHeute >= 0 && jetzt(s, yd) && yd == cfg.hellHeuteTag;
}

// Farbe und Helligkeit (0-255) im normalen Modus; false = Licht ist laut Zeitplan aus
bool normalLicht(CRGB &farbe, uint8_t &bri) {
  long imF = 0, len = 1;
  Zeitraum ph = zeitraum(imF, len);
  if (ph != P_MORGEN && ph != P_ABEND) return false;
  int pct;
  if (ph == P_MORGEN) {                       // langsam heller werden
    farbe = CRGB(cfg.tagR, cfg.tagG, cfg.tagB);
    long rampe = min(len, (long)MORGEN_RAMPE);
    pct = imF >= rampe ? AUTO_MAX : AUTO_MAX * imF / rampe;
  } else {                                    // je später, desto dunkler
    farbe = CRGB(cfg.nachtR, cfg.nachtG, cfg.nachtB);
    pct = AUTO_MAX - (AUTO_MAX - AUTO_MIN) * imF / len;
  }
  if (hellHeuteGilt()) pct = cfg.hellHeute;
  bri = max(pct * 255 / 100, 2);
  return true;
}

// Dürfen gerade Animationen (Nachrichten, Update-Farben) gezeigt werden? Setzt dabei die Helligkeit.
bool vorAnimation() {
  if (!cfg.nachrichten) return false;
  uint8_t base = 0;
  if (cfg.manuell) base = cfg.hell * 255 / 100;
  else {
    long a, b;
    Zeitraum ph = zeitraum(a, b);
    if (ph == P_NACHT || ph == P_UNBEKANNT) return false;   // nachts komplett dunkel
    CRGB f;
    normalLicht(f, base);                     // morgens/abends: aktuelle Helligkeit, tagsüber 0
  }
  FastLED.setBrightness(max(base, (uint8_t)ANIM_MIN));
  return true;
}

// ---------- Licht zeichnen (ca. 50x pro Sekunde) ----------
void render() {
  if (!cfg.manuell) {
    CRGB f;
    uint8_t bri;
    if (normalLicht(f, bri)) { fill_solid(leds, NUM_LEDS, f); FastLED.setBrightness(bri); }
    else FastLED.clear();
    FastLED.show();
    return;
  }

  FastLED.setBrightness(cfg.hell * 255 / 100);
  CRGB farbe(cfg.r, cfg.g, cfg.b);
  unsigned long t = millis();
  switch (cfg.effekt) {
    case E_AUS:
      FastLED.clear();
      break;
    case E_FARBE:
      fill_solid(leds, NUM_LEDS, farbe);
      break;
    case E_PULSE:                             // sanft heller und dunkler
      fill_solid(leds, NUM_LEDS, farbe);
      nscale8(leds, NUM_LEDS, beatsin8(10, 10, 255));
      break;
    case E_BEAT:                              // alle gleichzeitig an - aus - an ...
      if ((t / 500) % 2) fill_solid(leds, NUM_LEDS, farbe); else FastLED.clear();
      break;
    case E_ZUFALL:                            // zufällige LEDs gehen an und verglühen
      fadeToBlackBy(leds, NUM_LEDS, 12);
      if (random8() < 60) leds[random16(NUM_LEDS)] = farbe;
      break;
    case E_KERZE:                             // jede LED flackert unabhängig
      for (int i = 0; i < NUM_LEDS; i++) {
        leds[i] = CRGB(255, 90, 15);
        leds[i].nscale8(scale8(inoise8(i * 60, t / 3), 160) + 95);
      }
      break;
    case E_REGENBOGEN:
      fill_rainbow(leds, NUM_LEDS, t / 30, 3);
      break;
    case E_STERNE:                            // einzelne LEDs funkeln auf und verglühen
      fadeToBlackBy(leds, NUM_LEDS, 4);
      if (random8() < 50) leds[random16(NUM_LEDS)] = CRGB(180, 190, 255);
      break;
  }
  FastLED.show();
}

// ---------- Animationen bei Nachrichten (kurz, danach geht es mit dem Dauer-Effekt weiter) ----------
void pulseSpeed(CRGB c, int times, int ms) {
  for (int t = 0; t < times; t++) {
    for (int b = 0; b <= 255; b += 5) { fill_solid(leds, NUM_LEDS, c); nscale8(leds, NUM_LEDS, b); FastLED.show(); delay(ms); }
    for (int b = 255; b >= 0; b -= 5) { fill_solid(leds, NUM_LEDS, c); nscale8(leds, NUM_LEDS, b); FastLED.show(); delay(ms); }
  }
}

void pulse(CRGB c, int times) { pulseSpeed(c, times, 6); }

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
  if (vorAnimation()) pulse(CRGB::Orange, 2);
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
    if (Update.isRunning()) Update.abort();   // neuer Versuch von vorne (es wurde noch nichts geschrieben)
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
  if (vorAnimation()) {                     // während des Updates: schwach blau (nachts nicht)
    fill_solid(leds, NUM_LEDS, CRGB::Blue);
    nscale8(leds, NUM_LEDS, 40);
    FastLED.show();
  }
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
int parseZeit(String s) {                    // "7:30" -> 450, "24:00" -> 0, ungültig -> -2
  int h, m;
  if (sscanf(s.c_str(), "%d:%d", &h, &m) == 2 && m >= 0 && m < 60 && ((h >= 0 && h < 24) || (h == 24 && m == 0)))
    return (h * 60 + m) % 1440;
  return -2;
}

String zeitText(int m) {
  char b[6];
  snprintf(b, sizeof(b), "%02d:%02d", m / 60, m % 60);
  return b;
}

String hexText(uint8_t r, uint8_t g, uint8_t b) {
  char h[8];
  snprintf(h, sizeof(h), "%02x%02x%02x", r, g, b);
  return h;
}

struct Farbname { const char* name; uint32_t code; };
const Farbname FARBEN[] = {
  {"rot", 0xFF0000}, {"gruen", 0x00FF00}, {"grün", 0x00FF00}, {"blau", 0x0000FF},
  {"pink", 0xFF1480}, {"lila", 0x8000FF}, {"orange", 0xFF5000}, {"gelb", 0xFFB000},
  {"weiss", 0xFFFFFF}, {"weiß", 0xFFFFFF}, {"tuerkis", 0x00FFB0}, {"türkis", 0x00FFB0},
  {"warm", 0xFF7828},
};

bool parseFarbe(String s, CRGB &c) {          // Name oder Hex wie ff0080 / #ff0080
  for (const Farbname &f : FARBEN) if (s == f.name) { c = CRGB(f.code); return true; }
  if (s.startsWith("#")) s.remove(0, 1);
  if (s.length() != 6) return false;
  for (unsigned i = 0; i < s.length(); i++) if (!isxdigit(s[i])) return false;
  c = CRGB((uint32_t)strtoul(s.c_str(), nullptr, 16));
  return true;
}

int effektNummer(const String &name) {
  for (int i = 0; i < E_ANZAHL; i++) if (name == EFFEKT_NAMEN[i]) return i;
  return -1;
}

// "06:00 08:00" -> von/bis in Minuten
bool parseFenster(const String &arg, int16_t &von, int16_t &bis) {
  int sp = arg.indexOf(' ');
  if (sp < 0) return false;
  String b = arg.substring(sp + 1);
  b.trim();
  int v = parseZeit(arg.substring(0, sp)), w = parseZeit(b);
  if (v < 0 || w < 0) return false;
  von = v; bis = w;
  return true;
}

String statusText() {
  String s = "Version " VERSION ": ";
  if (cfg.manuell) {
    s += "manuell " + String(EFFEKT_NAMEN[cfg.effekt]);
    if (cfg.effekt >= E_FARBE && cfg.effekt <= E_ZUFALL) s += " " + hexText(cfg.r, cfg.g, cfg.b);
    s += ", hell " + String(cfg.hell) + "%";
  } else {
    long a, b;
    s += "normal (" + String(PHASE_NAMEN[zeitraum(a, b)]) + ")";
    s += ", hell " + (hellHeuteGilt() ? String(String((int)cfg.hellHeute) + "% bis Mitternacht") : String("automatisch"));
  }
  s += ", morgen " + zeitText(cfg.morgenVon) + "-" + zeitText(cfg.morgenBis);
  s += ", abend " + zeitText(cfg.abendVon) + "-" + zeitText(cfg.abendBis);
  s += ", tagfarbe " + hexText(cfg.tagR, cfg.tagG, cfg.tagB);
  s += ", nachtfarbe " + hexText(cfg.nachtR, cfg.nachtG, cfg.nachtB);
  s += ", nachrichten " + String(cfg.nachrichten ? "an" : "aus");
  long sec; int yd;
  s += ", uhrzeit " + (jetzt(sec, yd) ? zeitText(sec / 60) : String("unbekannt"));
  return s;
}

void handle(String msg) {
  msg.trim();
  msg.toLowerCase();
  Serial.println("Nachricht: " + msg);
  int sp = msg.indexOf(' ');
  String cmd = sp < 0 ? msg : msg.substring(0, sp);
  String arg = sp < 0 ? String("") : msg.substring(sp + 1);
  arg.trim();

  if (cmd == "update") { doUpdate(); return; }
  if (cmd == "status") { report(statusText()); return; }
  if (cmd == "hilfe")  { report(HILFE); return; }

  // kurze Animationen (nicht nachts im normalen Modus und nicht bei "nachrichten aus")
  if (cmd == "stefan" || cmd == "herz" || cmd == "whatsapp" || cmd == "party" || cmd == "gutenacht") {
    if (!vorAnimation()) return;
    if      (cmd == "stefan")    pulse(CRGB(255, 20, 80), 3);
    else if (cmd == "herz")      pulse(CRGB::Red, 5);
    else if (cmd == "whatsapp")  wave(CRGB::Green);
    else if (cmd == "party")     sparkle(5000);
    else if (cmd == "gutenacht") pulseSpeed(CRGB(40, 0, 255), 2, 20);
    return;
  }

  // Einstellungen (werden gespeichert)
  bool ok = true;
  CRGB c;
  if (cmd == "normal") cfg.manuell = 0;
  else if (cmd == "aus") { cfg.manuell = 1; cfg.effekt = E_AUS; }
  else if (cmd == "kerze" || cmd == "regenbogen" || cmd == "sterne") { cfg.manuell = 1; cfg.effekt = effektNummer(cmd); }
  else if (cmd == "farbe") {                  // "farbe rot" oder "farbe rot pulse|beat|zufall"
    int s2 = arg.indexOf(' ');
    String name = s2 < 0 ? arg : arg.substring(0, s2);
    String art = s2 < 0 ? String("") : arg.substring(s2 + 1);
    art.trim();
    int e = art.length() ? effektNummer(art) : E_FARBE;
    if (parseFarbe(name, c) && (e == E_FARBE || e == E_PULSE || e == E_BEAT || e == E_ZUFALL)) {
      cfg.r = c.r; cfg.g = c.g; cfg.b = c.b;
      cfg.effekt = e;
      cfg.manuell = 1;
    } else ok = false;
  }
  else if (cmd == "tagfarbe" && parseFarbe(arg, c))   { cfg.tagR = c.r;   cfg.tagG = c.g;   cfg.tagB = c.b; }
  else if (cmd == "nachtfarbe" && parseFarbe(arg, c)) { cfg.nachtR = c.r; cfg.nachtG = c.g; cfg.nachtB = c.b; }
  else if (cmd == "hell") {
    int h = arg.toInt();
    long s; int yd;
    if (!(arg.length() && isDigit(arg[0]) && h <= 100)) ok = false;
    else if (cfg.manuell) cfg.hell = h;                          // manuell: bleibt so
    else if (jetzt(s, yd)) { cfg.hellHeute = h; cfg.hellHeuteTag = yd; }   // normal: nur bis Mitternacht
    else ok = false;
  }
  else if (cmd == "morgen") ok = parseFenster(arg, cfg.morgenVon, cfg.morgenBis);
  else if (cmd == "abend")  ok = parseFenster(arg, cfg.abendVon, cfg.abendBis);
  else if (cmd == "nachrichten") {
    if (arg == "an") cfg.nachrichten = 1;
    else if (arg == "aus") cfg.nachrichten = 0;
    else ok = false;
  }
  else if (cmd == "tagfarbe" || cmd == "nachtfarbe") ok = false;  // Farbe nicht erkannt
  else { if (vorAnimation()) wave(CRGB::White); return; }        // unbekannt: kurz weiß

  if (!ok) { report("Nicht verstanden: \"" + msg + "\" (\"hilfe\" zeigt alle Befehle)"); return; }
  saveConfig();
  report(statusText());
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
    FastLED.setBrightness(60);
    while (true) { pulse(CRGB::Red, 1); delay(1000); }
  }
  wifiMulti.addAP(s1.c_str(), p1.c_str());
  if (s2 != "") wifiMulti.addAP(s2.c_str(), p2.c_str());
}

void connectWiFi() {
  Serial.print("Verbinde WLAN");
  while (wifiMulti.run() != WL_CONNECTED) { Serial.print("."); render(); delay(500); }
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
  loadConfig();
  render();
  loadSecrets();
  connectWiFi();
  configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");   // Uhrzeit für den Zeitplan
  struct tm t;
  getLocalTime(&t, 5000);                     // bis zu 5 s auf die Uhrzeit warten
  if (vorAnimation()) wave(CRGB::Blue);       // "bin online" (nachts nicht)
  report(String("online, Version " VERSION ", WLAN ") + WiFi.SSID());
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { client.stop(); connectWiFi(); }

  // ntfy schickt alle ~45 s ein Keepalive; kommt 2 min nichts, Verbindung neu aufbauen
  if (client.connected() && millis() - lastData > 120000) { Serial.println("ntfy: Timeout"); client.stop(); }

  static unsigned long nextTry = 0;
  if (!client.connected() && millis() >= nextTry) {
    if (!connectNtfy()) nextTry = millis() + 5000;
  }

  while (client.connected() && client.available() > 0) {
    String line = client.readStringUntil('\n');
    lastData = millis();
    line.trim();
    if (line.length() > 0) handle(line);   // leere Zeilen = Keepalive
  }

  static unsigned long lastFrame = 0;
  if (millis() - lastFrame >= 20) { lastFrame = millis(); render(); }
  delay(2);
}
