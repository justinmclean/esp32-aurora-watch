// Aurora watch, for the M5Stack CoreS3.
//
// When it's worth looking south for the aurora australis, from NOAA's Space Weather Prediction
// Center (SWPC). Three screens:
//   Now:    a verdict, with what it's based on: NOAA's aurora model (OVATION) for the band up to
//           about 900 km south of you, the planetary Kp index against the Kp you'd need at your
//           geomagnetic latitude, the solar wind, and whether it's dark.
//   Map:    NOAA's aurora forecast map of the southern hemisphere, cut to Australia and New
//           Zealand's side.
//   3 days: NOAA's Kp forecast, 3 hours a bar, with a line at the Kp you'd need.
//
// The Kp you'd need is a rule of thumb: the aurora's edge sits near geomagnetic latitude
// 66.5 - 2.05 Kp, and you can see it on the horizon from about 4.5 degrees further away.
// A phone camera sees fainter aurora than your eyes, so it's worth trying a little below that.
//
// Data: NOAA SWPC, public domain. NOAA asks for credit and doesn't endorse this app.
//
// First run: the board makes its own Wi-Fi network, Aurora-Watch. Join it from a phone and fill
// in your Wi-Fi, your rough latitude and longitude, and your time zone. They're kept on the
// board only. Leave the location blank and the board guesses it from your internet address.
//
// Serial: "stats" prints the readings; "fetch" fetches everything now; "shot" sends the screen
// to tools/screenshot.py; "tap X Y" touches it.
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <time.h>
#include "root_ca.h"

static const int W = 240, H = 320;                  // portrait, as the other CoreS3 demos
static const int BAR_H = 20, AREA_Y = BAR_H, BTN_Y = 280, BTN_H = 38, NBTN = 4, BTN_W = W / NBTN;
static const int AREA_H = BTN_Y - 2 - AREA_Y;

static const char *AP_NAME = "Aurora-Watch";
static const char *SWPC = "https://services.swpc.noaa.gov/";
static const uint32_t FAST_MS = 5 * 60000, OVATION_MS = 10 * 60000, FORECAST_MS = 3 * 3600000;

static const char *ZONES[][3] = {
  {"Sydney, Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3",
   " Australia/Sydney Australia/Melbourne Australia/Canberra Australia/Currie "},
  {"Hobart", "AEST-10AEDT,M10.1.0,M4.1.0/3", " Australia/Hobart "},
  {"Brisbane", "AEST-10", " Australia/Brisbane Australia/Lindeman "},
  {"Adelaide", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", " Australia/Adelaide Australia/Broken_Hill "},
  {"Darwin", "ACST-9:30", " Australia/Darwin "},
  {"Perth", "AWST-8", " Australia/Perth "},
  {"Lord Howe Island", "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0", " Australia/Lord_Howe "},
};

// ---- state -----------------------------------------------------------------------------------
static Preferences prefs;
static char tz[48] = "AEST-10AEDT,M10.1.0,M4.1.0/3";
static float latDeg, lonDeg;
static bool haveLocation;

enum { SC_NOW, SC_MAP, SC_DAYS };
static int screen = SC_NOW;
static SemaphoreHandle_t lock;
static volatile uint32_t gen;                       // bumps when new data arrives
static volatile bool fetchAll;

// What the feeds say. NAN until known.
static float kpNow = NAN, bz = NAN, bt = NAN, speed = NAN;
static int chance = -1;                             // OVATION's highest % in the band south of you
static time_t ovationFor;                           // the time OVATION's forecast is for
static const int MAX_FC = 40;
static time_t fcTime[MAX_FC];
static float fcKp[MAX_FC];
static bool fcPredicted[MAX_FC];
static int nFc;
static time_t updated;
static char netError[64];
static uint8_t *mapJpg;                             // the aurora map as downloaded
static size_t mapLen;
static const size_t MAP_MAX = 250000;

static void *bigAlloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  return p ? p : malloc(n);
}

// ---- sums ------------------------------------------------------------------------------------
// Geomagnetic latitude from a tilted dipole, north geomagnetic pole at 80.8 N, 72.8 W (IGRF, 2025).
static float geomagLat(float lat, float lon) {
  const float pLat = 80.8f * DEG_TO_RAD, pLon = -72.8f * DEG_TO_RAD;
  float a = lat * DEG_TO_RAD, b = lon * DEG_TO_RAD;
  return asinf(sinf(a) * sinf(pLat) + cosf(a) * cosf(pLat) * cosf(b - pLon)) * RAD_TO_DEG;
}

// The Kp at which the aurora should reach your horizon.
static float kpNeeded() {
  float k = (66.5f - 4.5f - fabsf(geomagLat(latDeg, lonDeg))) / 2.05f;
  return constrain(k, 0.0f, 9.0f);
}

static time_t utcFromCivil(int y, int mon, int d, int h, int mi, int s) {   // mon 1-12
  y -= mon <= 2;
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = y - era * 400;
  unsigned doy = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = era * 146097L + doe - 719468;
  return days * 86400 + h * 3600 + mi * 60 + s;
}

static time_t parseIso(const char *s) {             // "2026-12-14T09:53:00", UTC
  int y, mo, d, h, mi, se = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 5) return 0;
  return utcFromCivil(y, mo, d, h, mi, se);
}

// The sun's height above the horizon, degrees (NOAA's low-precision formulas, good to about
// a degree, plenty for "is it dark").
static float sunAltitude(time_t t) {
  double d = (t - 946728000.0) / 86400.0;          // days since 2000-01-01 12:00 UTC
  double g = fmod(357.529 + 0.98560028 * d, 360) * DEG_TO_RAD;
  double q = fmod(280.459 + 0.98564736 * d, 360);
  double L = (q + 1.915 * sin(g) + 0.020 * sin(2 * g)) * DEG_TO_RAD;
  double e = (23.439 - 0.00000036 * d) * DEG_TO_RAD;
  double ra = atan2(cos(e) * sin(L), cos(L));
  double dec = asin(sin(e) * sin(L));
  double gmst = fmod(18.697374558 + 24.06570982441908 * d, 24) * 15 * DEG_TO_RAD;
  double ha = gmst + lonDeg * DEG_TO_RAD - ra;
  double lat = latDeg * DEG_TO_RAD;
  return asin(sin(lat) * sin(dec) + cos(lat) * cos(dec) * cos(ha)) * RAD_TO_DEG;
}

static const float DARK = -12;                      // nautical twilight: dark enough for aurora

// The next time, within a day, that it turns dark (wantDark) or light. 0 if not found.
static time_t nextChange(time_t from, bool wantDark) {
  for (time_t t = from; t < from + 86400; t += 300)
    if ((sunAltitude(t) < DARK) == wantDark) return t;
  return 0;
}

// ---- settings --------------------------------------------------------------------------------
static void loadSettings() {
  prefs.begin("aurora", true);
  haveLocation = prefs.isKey("lat");
  latDeg = prefs.getFloat("lat", 0);
  lonDeg = prefs.getFloat("lon", 0);
  prefs.getString("tz", tz, sizeof tz);
  prefs.end();
}

static void saveSettings(float lat, float lon, const char *zone) {
  prefs.begin("aurora", false);
  prefs.putFloat("lat", lat);
  prefs.putFloat("lon", lon);
  if (zone && zone[0]) prefs.putString("tz", zone);
  prefs.end();
}

// ---- fetching --------------------------------------------------------------------------------
// Opens a GET to SWPC. HTTP/1.0, so the reply comes plain, not in chunks. range, if given,
// asks for only part of the file ("bytes=1000-1999").
static bool openGet(HTTPClient &http, WiFiClientSecure &client, const char *path, const char *range = nullptr) {
  client.setCACert(ROOT_CA);
  String url = String(SWPC) + path;
  if (!http.begin(client, url)) { snprintf(netError, sizeof netError, "can't open %s", path); return false; }
  http.setTimeout(20000);
  http.useHTTP10(true);
  if (range) http.addHeader("Range", range);
  int status = http.GET();
  if (status != 200 && !(range && status == 206)) {
    snprintf(netError, sizeof netError, "NOAA answered %d", status);
    http.end();
    return false;
  }
  return true;
}

static bool getText(const char *path, String &body, const char *range = nullptr) {
  WiFiClientSecure client;
  HTTPClient http;
  if (!openGet(http, client, path, range)) return false;
  body = http.getString();
  http.end();
  return body.length() > 0;
}

// A number after "key": in s, from position from. NAN if missing or null.
static float numberAfter(const String &s, const char *key, int from = 0) {
  int i = s.indexOf(key, from);
  if (i < 0) return NAN;
  i += strlen(key);
  while (i < (int)s.length() && (s[i] == ' ' || s[i] == ':' || s[i] == '"')) i++;
  if (s.startsWith("null", i)) return NAN;
  return s.substring(i).toFloat();
}

static void fetchFast() {
  String body;
  // The estimated Kp, minute by minute: the last entry is the latest.
  if (getText("json/planetary_k_index_1m.json", body)) {
    int last = body.lastIndexOf("\"estimated_kp\"");
    float k = last >= 0 ? numberAfter(body, "\"estimated_kp\"", last) : NAN;
    xSemaphoreTake(lock, portMAX_DELAY);
    kpNow = k;
    xSemaphoreGive(lock);
  }
  if (getText("products/summary/solar-wind-mag-field.json", body)) {
    float z = numberAfter(body, "\"bz_gsm\""), t = numberAfter(body, "\"bt\"");
    xSemaphoreTake(lock, portMAX_DELAY);
    bz = z;
    bt = t;
    xSemaphoreGive(lock);
  }
  if (getText("products/summary/solar-wind-speed.json", body)) {
    float v = numberAfter(body, "\"proton_speed\"");
    xSemaphoreTake(lock, portMAX_DELAY);
    speed = v;
    xSemaphoreGive(lock);
  }
}

// OVATION: [longitude, latitude, aurora %] for the whole Earth, about 900 KB, in order of
// longitude, about 2.6 KB a degree. The board wants only the highest % between your latitude
// and 8 degrees south of it (about 900 km: aurora 100 to 300 km up shows on the horizon from
// that far), within 12 degrees of your longitude. So it asks for just that part of the file
// (an HTTP range, about 120 KB), and the whole file only if that doesn't cover it.
static const char *OVATION = "json/ovation_aurora_latest.json";

// Reads [lon, lat, %] triples from a reply, which may start part-way through one. Returns
// false on a cut-off reply. Fills the highest % in the band and the longitudes seen.
static bool scanOvation(HTTPClient &http, float myLon, int &best, int &lonMin, int &lonMax) {
  WiFiClient *s = http.getStreamPtr();
  int nv = 0, v[3];
  long num = 0;
  bool inNum = false, neg = false, inTriple = false;
  static uint8_t buf[1024];
  uint32_t start = millis();
  while (true) {
    if (millis() - start > 60000) return false;
    int n = s->available();
    if (n <= 0) {
      if (!http.connected()) return true;
      delay(2);
      continue;
    }
    n = s->readBytes(buf, min(n, (int)sizeof buf));
    for (int k = 0; k < n; k++) {
      char c = buf[k];
      if (c == '-') { neg = true; continue; }
      if (c >= '0' && c <= '9') { num = num * 10 + (c - '0'); inNum = true; continue; }
      if (inNum) {
        if (nv < 3) v[nv++] = neg ? -num : num;
        num = 0;
        inNum = false;
      }
      neg = false;
      if (c == '[') { inTriple = true; nv = 0; }
      else if (c == ']') {
        if (inTriple && nv == 3 && v[0] >= 0 && v[0] < 360) {   // a whole triple, not the tail of one
          lonMin = min(lonMin, v[0]);
          lonMax = max(lonMax, v[0]);
          float dLon = fabsf(v[0] - myLon);
          if (dLon > 180) dLon = 360 - dLon;
          if (dLon <= 12 && v[1] <= latDeg && v[1] >= latDeg - 8 && v[2] > best) best = v[2];
        }
        inTriple = false;
      }
    }
  }
}

static void fetchOvation() {
  // The time the forecast is for, from the first few hundred bytes.
  String head;
  time_t forTime = 0;
  if (getText(OVATION, head, "bytes=0-299")) {
    int f = head.indexOf("\"Forecast Time\"");
    if (f >= 0) forTime = parseIso(head.c_str() + f + 18);
  }
  float myLon = lonDeg < 0 ? lonDeg + 360 : lonDeg;
  int lo = (int)floorf(myLon) - 12, hi = (int)ceilf(myLon) + 12;
  int best = 0, lonMin = 999, lonMax = -1;
  bool ok = false;
  if (lo >= 0 && hi < 360) {                        // the band doesn't cross 0 degrees
    char range[40];
    snprintf(range, sizeof range, "bytes=%ld-%ld", lo * 2300L, (hi + 1) * 2800L);
    WiFiClientSecure client;
    HTTPClient http;
    if (openGet(http, client, OVATION, range)) {
      ok = scanOvation(http, myLon, best, lonMin, lonMax) && lonMin <= lo && lonMax >= hi;
      http.end();
    }
    if (!ok) Serial.printf("OVATION range %s covered %d-%d, not %d-%d: fetching it all\n", range, lonMin, lonMax, lo, hi);
  }
  if (!ok) {
    best = 0;
    lonMin = 999;
    lonMax = -1;
    WiFiClientSecure client;
    HTTPClient http;
    if (!openGet(http, client, OVATION)) return;
    ok = scanOvation(http, myLon, best, lonMin, lonMax);
    http.end();
    if (!ok) { snprintf(netError, sizeof netError, "aurora model cut short"); return; }
  }
  xSemaphoreTake(lock, portMAX_DELAY);
  chance = best;
  ovationFor = forTime;
  xSemaphoreGive(lock);
}

// The 3-day Kp forecast: observed for the past week, predicted for the next 3 days.
static void fetchForecast() {
  String body;
  if (!getText("products/noaa-planetary-k-index-forecast.json", body)) return;
  time_t now = time(nullptr);
  xSemaphoreTake(lock, portMAX_DELAY);
  nFc = 0;
  for (int i = body.indexOf("{\"time_tag\""); i >= 0 && nFc < MAX_FC; i = body.indexOf("{\"time_tag\"", i + 1)) {
    time_t t = parseIso(body.c_str() + i + 13);
    if (t + 3 * 3600 < now - 3 * 3600) continue;   // from the last few hours on
    fcTime[nFc] = t;
    fcKp[nFc] = numberAfter(body, "\"kp\"", i);
    int end = body.indexOf('}', i);
    fcPredicted[nFc] = body.substring(i, end).indexOf("predicted") >= 0;
    nFc++;
  }
  xSemaphoreGive(lock);
}

static void fetchMap() {
  WiFiClientSecure client;
  HTTPClient http;
  if (!openGet(http, client, "images/animations/ovation/south/latest.jpg")) return;
  int want = http.getSize();
  WiFiClient *s = http.getStreamPtr();
  static uint8_t *tmp = (uint8_t *)bigAlloc(MAP_MAX);
  int got = 0;
  uint32_t start = millis();
  while ((want < 0 || got < want) && got < (int)MAP_MAX && millis() - start < 30000) {
    int n = s->available();
    if (n > 0) got += s->readBytes(tmp + got, min(n, (int)MAP_MAX - got));
    else if (!http.connected()) break;
    else delay(2);
  }
  http.end();
  if (want > 0 && got != want) { snprintf(netError, sizeof netError, "map cut short"); return; }
  xSemaphoreTake(lock, portMAX_DELAY);
  memcpy(mapJpg, tmp, got);
  mapLen = got;
  xSemaphoreGive(lock);
}

static void netTask(void *) {
  uint32_t lastFast = 0, lastOv = 0, lastFc = 0, lastMap = 0;
  bool first = true;
  for (;;) {
    if (!WiFi.isConnected()) { WiFi.reconnect(); vTaskDelay(pdMS_TO_TICKS(10000)); continue; }
    uint32_t ms = millis();
    bool all = fetchAll || first;
    fetchAll = false;
    bool did = false;
    netError[0] = 0;
    // Small things first, so the screens fill quickly; OVATION, 900 KB, last.
    if (all || ms - lastFast >= FAST_MS) { fetchFast(); lastFast = ms; did = true; gen = gen + 1; }
    if (all || ms - lastMap >= (mapLen ? OVATION_MS : 30000)) { fetchMap(); lastMap = millis(); did = true; gen = gen + 1; }
    if (all || ms - lastFc >= FORECAST_MS) { fetchForecast(); lastFc = ms; did = true; gen = gen + 1; }
    if (all || ms - lastOv >= OVATION_MS) { fetchOvation(); lastOv = ms; did = true; }
    if (did) {
      updated = time(nullptr);
      gen = gen + 1;
      Serial.printf("updated: Kp %.2f, Bz %.0f, %.0f km/s, chance %d%%, %d forecast, map %u%s%s\n", kpNow, bz, speed,
                    chance, nFc, (unsigned)mapLen, netError[0] ? ", error: " : "", netError);
    }
    first = false;
    for (int i = 0; i < 50 && !fetchAll; i++) vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ---- drawing ---------------------------------------------------------------------------------
static M5Canvas area(&M5.Display);

static void drawBar() {
  M5.Display.fillRect(0, 0, W, BAR_H, 0x10A2);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_WHITE);
  M5.Display.setTextDatum(middle_left);
  M5.Display.drawString("Aurora watch", 4, BAR_H / 2);
  time_t now = time(nullptr);
  struct tm l;
  localtime_r(&now, &l);
  char s[16];
  strftime(s, sizeof s, "%H:%M", &l);
  M5.Display.setTextDatum(middle_right);
  M5.Display.drawString(s, W - 4, BAR_H / 2);
}

static void drawButtons() {
  static const char *labels[NBTN] = {"Now", "Map", "3 days", "Set"};
  for (int i = 0; i < NBTN; i++) {
    bool on = i == screen;
    M5.Display.fillRoundRect(i * BTN_W + 2, BTN_Y, BTN_W - 4, BTN_H, 6, on ? 0x2A69 : 0x3186);
    M5.Display.setTextColor(TFT_WHITE);
    M5.Display.setTextDatum(middle_center);
    M5.Display.setFont(&fonts::FreeSansBold9pt7b);
    M5.Display.drawString(labels[i], i * BTN_W + BTN_W / 2, BTN_Y + BTN_H / 2);
  }
}

static void hm(time_t t, char *out, size_t n) {
  struct tm l;
  localtime_r(&t, &l);
  strftime(out, n, "%H:%M", &l);
}

static void line(int &y, const char *label, const char *value, uint16_t colour = TFT_WHITE) {
  area.setFont(&fonts::Font2);
  area.setTextDatum(top_left);
  area.setTextColor(TFT_LIGHTGREY);
  area.drawString(label, 6, y);
  area.setTextDatum(top_right);
  area.setTextColor(colour);
  area.drawString(value, W - 6, y);
  y += 20;
}

static void drawNow() {
  time_t now = time(nullptr);
  bool dark = sunAltitude(now) < DARK;
  float need = kpNeeded();
  // The verdict.
  const char *say1, *say2;
  uint16_t colour;
  bool strong = chance >= 30 || (!isnan(kpNow) && kpNow >= need);
  bool maybe = chance >= 10 || (!isnan(kpNow) && kpNow >= need - 1);
  if (isnan(kpNow) && chance < 0) { say1 = "Fetching..."; say2 = ""; colour = TFT_LIGHTGREY; }
  else if (strong) { say1 = dark ? "Look south now!" : "Strong, but it's light"; say2 = dark ? "" : "Look once it's dark"; colour = TFT_GREEN; }
  else if (maybe) { say1 = "Worth a look"; say2 = dark ? "Try a phone camera, facing south" : "Once it's dark, with a camera"; colour = TFT_YELLOW; }
  else { say1 = "Unlikely now"; say2 = "Not strong enough this far north"; colour = TFT_LIGHTGREY; }
  area.setTextDatum(top_center);
  area.setFont(&fonts::FreeSansBold12pt7b);
  if (area.textWidth(say1) > W - 8) area.setFont(&fonts::FreeSansBold9pt7b);   // too wide: smaller
  area.setTextColor(colour);
  area.drawString(say1, W / 2, 10);
  area.setFont(&fonts::Font2);
  area.setTextColor(TFT_LIGHTGREY);
  area.drawString(say2, W / 2, 40);

  int y = 70;
  char s[48];
  if (chance >= 0) snprintf(s, sizeof s, "%d%%", chance); else strcpy(s, "-");
  line(y, "Chance south of you", s, chance >= 30 ? TFT_GREEN : chance >= 10 ? TFT_YELLOW : TFT_WHITE);
  if (!isnan(kpNow)) snprintf(s, sizeof s, "%.1f", kpNow); else strcpy(s, "-");
  line(y, "Kp now", s, !isnan(kpNow) && kpNow >= need ? TFT_GREEN : TFT_WHITE);
  snprintf(s, sizeof s, "about %.0f", need);
  line(y, "Kp needed here", s);
  if (!isnan(speed)) snprintf(s, sizeof s, "%.0f km/s", speed); else strcpy(s, "-");
  line(y, "Solar wind", s, speed >= 500 ? TFT_YELLOW : TFT_WHITE);
  if (!isnan(bz)) snprintf(s, sizeof s, "%+.0f nT", bz); else strcpy(s, "-");
  line(y, "Bz (below 0 helps)", s, !isnan(bz) && bz <= -5 ? TFT_GREEN : TFT_WHITE);
  char a[8], b[8];
  if (dark) {
    time_t light = nextChange(now, false);
    hm(light, a, sizeof a);
    snprintf(s, sizeof s, "yes, until %s", a);
  } else {
    time_t d1 = nextChange(now, true), d2 = d1 ? nextChange(d1, false) : 0;
    if (d1) { hm(d1, a, sizeof a); hm(d2, b, sizeof b); snprintf(s, sizeof s, "%s-%s", a, b); }
    else strcpy(s, "not tonight");
  }
  line(y, dark ? "Dark" : "Dark from", s);
  snprintf(s, sizeof s, "%.1f %s", fabsf(geomagLat(latDeg, lonDeg)), geomagLat(latDeg, lonDeg) < 0 ? "S" : "N");
  line(y, "Geomagnetic latitude", s);

  area.setFont(&fonts::Font2);
  area.setTextDatum(bottom_left);
  area.setTextColor(TFT_DARKGREY);
  if (updated) { hm(updated, a, sizeof a); snprintf(s, sizeof s, "Data: NOAA SWPC, %s", a); }
  else strcpy(s, "Data: NOAA SWPC");
  area.drawString(netError[0] ? netError : s, 6, AREA_H - 2);
}

// NOAA's map is 800 x 800 with the south pole in the middle; decoded at half size, the
// 240 x 240 from (0, 80) holds Australia, New Zealand and the aurora oval.
static void drawMap() {
  if (!mapLen) {
    area.setFont(&fonts::Font2);
    area.setTextDatum(middle_center);
    area.setTextColor(TFT_LIGHTGREY);
    area.drawString("Fetching NOAA's map...", W / 2, AREA_H / 2);
    return;
  }
  area.drawJpg(mapJpg, mapLen, 0, -80, 0, 0, 0, 0, 0.5f, 0.5f);
  area.fillRect(0, 240, W, AREA_H - 240, TFT_BLACK);
  area.setFont(&fonts::Font2);
  area.setTextDatum(top_left);
  area.setTextColor(TFT_LIGHTGREY);
  char s[48], a[8];
  if (ovationFor) { hm(ovationFor, a, sizeof a); snprintf(s, sizeof s, "Forecast for %s. Green: 10%%+", a); }
  else strcpy(s, "Green: 10% chance or more");
  area.drawString(s, 4, 242);
}

// Kp, 3 hours a bar: grey observed, blue predicted, green where it reaches the Kp you need.
static void drawDays() {
  float need = kpNeeded();
  const int X0 = 22, Y0 = 16, GH = 190, GW = W - X0 - 6;
  area.setFont(&fonts::Font0);
  area.setTextColor(TFT_DARKGREY);
  area.setTextDatum(middle_right);
  for (int k = 0; k <= 9; k += 3) {
    int y = Y0 + GH - k * GH / 9;
    area.drawFastHLine(X0, y, GW, 0x2104);
    char s[4];
    snprintf(s, sizeof s, "%d", k);
    area.drawString(s, X0 - 4, y);
  }
  if (!nFc) {
    area.setFont(&fonts::Font2);
    area.setTextDatum(middle_center);
    area.setTextColor(TFT_LIGHTGREY);
    area.drawString("Fetching the forecast...", W / 2, AREA_H / 2);
    return;
  }
  int n = min(nFc, 26);
  int bw = GW / n;
  time_t now = time(nullptr);
  for (int i = 0; i < n; i++) {
    float k = isnan(fcKp[i]) ? 0 : fcKp[i];
    int h = max(1, (int)(k * GH / 9));
    uint16_t c = k >= need ? TFT_GREEN : fcPredicted[i] ? 0x3B7B : TFT_DARKGREY;
    area.fillRect(X0 + i * bw + 1, Y0 + GH - h, bw - 2, h, c);
    if (now >= fcTime[i] && now < fcTime[i] + 3 * 3600) area.drawRect(X0 + i * bw, Y0, bw, GH, TFT_WHITE);
    // A day's name at local midnight.
    struct tm l;
    localtime_r(&fcTime[i], &l);
    if (l.tm_hour < 3) {
      char d[8];
      strftime(d, sizeof d, "%a", &l);
      area.drawFastVLine(X0 + i * bw, Y0, GH, 0x4208);
      area.setTextDatum(top_left);
      area.setTextColor(TFT_LIGHTGREY);
      area.drawString(d, X0 + i * bw + 2, Y0 + GH + 4);
    }
  }
  int ny = Y0 + GH - (int)(need * GH / 9);
  for (int x = X0; x < X0 + GW; x += 6) area.drawFastHLine(x, ny, 3, TFT_YELLOW);
  area.setFont(&fonts::Font2);
  area.setTextDatum(top_left);
  area.setTextColor(TFT_LIGHTGREY);
  char s[48];
  snprintf(s, sizeof s, "Kp, 3 hours a bar. Yellow: Kp %.0f,", need);
  area.drawString(s, 4, Y0 + GH + 18);
  area.drawString("needed here. Data: NOAA SWPC", 4, Y0 + GH + 34);
}

static void drawScreen() {
  xSemaphoreTake(lock, portMAX_DELAY);
  area.fillSprite(TFT_BLACK);
  if (screen == SC_NOW) drawNow();
  else if (screen == SC_MAP) drawMap();
  else drawDays();
  xSemaphoreGive(lock);
  area.pushSprite(0, AREA_Y);
}

// ---- set-up page -----------------------------------------------------------------------------
static void status(const char *a, const char *b = "", uint16_t colour = TFT_WHITE) {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::FreeSansBold9pt7b);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(colour);
  M5.Display.drawString(a, W / 2, H / 2 - 12);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_LIGHTGREY);
  M5.Display.drawString(b, W / 2, H / 2 + 14);
}

// Rough location and time zone from the board's internet address, via ip-api.com (free, no
// key, plain HTTP only). Usually right to the city. Leaves zone empty if it isn't in the list.
static bool guessLocation(float &lat, float &lon, char *zone, size_t zoneLen) {
  WiFiClient client;
  HTTPClient http;
  if (!http.begin(client, "http://ip-api.com/json/?fields=status,lat,lon,timezone")) return false;
  http.setTimeout(8000);
  int code = http.GET();
  String body = code == 200 ? http.getString() : String();
  http.end();
  int a = body.indexOf("\"lat\":"), b = body.indexOf("\"lon\":"), c = body.indexOf("\"timezone\":\"");
  if (body.indexOf("success") < 0 || a < 0 || b < 0) return false;
  lat = body.substring(a + 6).toFloat();
  lon = body.substring(b + 6).toFloat();
  zone[0] = 0;
  if (c >= 0) {
    String name = " " + body.substring(c + 12, body.indexOf('"', c + 12)) + " ";
    for (auto &z : ZONES)
      if (strstr(z[2], name.c_str())) { strncpy(zone, z[1], zoneLen - 1); zone[zoneLen - 1] = 0; }
  }
  return true;
}

static bool clicked(int &x, int &y);

// Back is offered only when the board already has Wi-Fi: on first run there's nothing to go
// back to. Saving restarts the board with the new settings.
static void runSetupPortal() {
  bool canGoBack = WiFi.isConnected();
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setFont(&fonts::FreeSansBold9pt7b);
  M5.Display.setTextDatum(top_center);
  M5.Display.setTextColor(TFT_WHITE);
  M5.Display.drawString("Setup", W / 2, 10);
  M5.Display.setFont(&fonts::Font2);
  M5.Display.setTextColor(TFT_LIGHTGREY);
  M5.Display.drawString("Scan to join this board's Wi-Fi,", W / 2, 36);
  M5.Display.drawString("or join Aurora-Watch", W / 2, 54);
  char qr[64];
  snprintf(qr, sizeof qr, "WIFI:T:nopass;S:%s;;", AP_NAME);
  // A white border round the code (its "quiet zone", 4 modules): phone cameras can't find a
  // code drawn edge to edge on a black screen.
  M5.Display.fillRect((W - 170) / 2, 70, 170, 170, TFT_WHITE);
  M5.Display.qrcode(qr, (W - 138) / 2, 86, 138);
  M5.Display.drawString("Fill in the page that opens.", W / 2, 248);
  M5.Display.drawString("If none opens, go to 192.168.4.1", W / 2, 266);
  if (canGoBack) {
    M5.Display.fillRoundRect(60, 284, 120, 32, 6, 0x3186);
    M5.Display.setFont(&fonts::FreeSansBold9pt7b);
    M5.Display.setTextColor(TFT_WHITE);
    M5.Display.setTextDatum(middle_center);
    M5.Display.drawString("Back", W / 2, 300);
  } else M5.Display.drawString("Closes after 10 minutes.", W / 2, 286);

  float lat = latDeg, lon = lonDeg;
  bool known = haveLocation;
  if (!known && WiFi.isConnected()) {
    char zone[48];
    if (guessLocation(lat, lon, zone, sizeof zone)) { known = true; if (zone[0]) strcpy(tz, zone); }
  }
  char latS[16], lonS[16];
  snprintf(latS, sizeof latS, known ? "%.2f" : "", lat);
  snprintf(lonS, sizeof lonS, known ? "%.2f" : "", lon);
  static String zoneHtml;
  zoneHtml = "<br><label>Time zone</label><select onchange=\"document.getElementById('tz').value=this.value\">";
  for (auto &z : ZONES)
    zoneHtml += String("<option value='") + z[1] + "'" + (strcmp(z[1], tz) ? "" : " selected") + ">" + z[0] + "</option>";
  zoneHtml += "</select>";
  WiFiManagerParameter intro("<p>Your rough location, to 2 decimal places, is enough: it stays on this board. "
                             "South is negative, e.g. Hobart is -42.88, 147.33. Leave it blank and the board "
                             "guesses it from your internet address once it's online.</p>");
  WiFiManagerParameter latP("lat", "Latitude", latS, 15, "type='number' step='any'");
  WiFiManagerParameter lonP("lon", "Longitude", lonS, 15, "type='number' step='any'");
  WiFiManagerParameter zoneP(zoneHtml.c_str());
  WiFiManagerParameter tzP("tz", "Time zone rule (filled in from the list)", tz, 47);
  WiFiManager wm;
  wm.setTitle("Aurora watch");
  wm.setParamsPage(true);                           // location on its own page: no need to retype Wi-Fi
  std::vector<const char *> menu = {"wifi", "param", "exit"};
  wm.setMenu(menu);
  wm.addParameter(&intro);
  wm.addParameter(&latP);
  wm.addParameter(&lonP);
  wm.addParameter(&zoneP);
  wm.addParameter(&tzP);
  wm.setBreakAfterConfig(true);
  wm.setConfigPortalTimeout(600);
  bool saved = false;
  auto save = [&] {
    saved = true;
    if (strlen(latP.getValue()) && strlen(lonP.getValue()))
      saveSettings(atof(latP.getValue()), atof(lonP.getValue()), tzP.getValue());
    else if (strlen(tzP.getValue())) {
      prefs.begin("aurora", false);
      prefs.putString("tz", tzP.getValue());
      prefs.end();
    }
  };
  wm.setSaveConfigCallback(save);
  wm.setSaveParamsCallback([&] { save(); wm.stopConfigPortal(); });
  wm.setConfigPortalBlocking(false);              // so the screen can still be touched
  wm.startConfigPortal(AP_NAME);
  uint32_t start = millis();
  bool back = false;
  while (wm.getConfigPortalActive() && millis() - start < 600000) {
    wm.process();
    int x, y;
    if (canGoBack && clicked(x, y) && y >= 280 && x >= 50 && x < 190) { back = true; break; }
    delay(5);
  }
  if (back && !saved) {
    wm.stopConfigPortal();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    if (!WiFi.isConnected()) WiFi.begin();
    return;
  }
  status("Restarting", "", TFT_CYAN);
  delay(1000);
  ESP.restart();
}

static bool connectWifi() {
  status("Joining Wi-Fi", "");
  WiFi.mode(WIFI_STA);
  WiFi.begin();                                     // the network saved by the set-up page
  for (int i = 0; i < 150 && !WiFi.isConnected(); i++) delay(100);
  return WiFi.isConnected();
}

static void setClock() {
  status("Setting the clock", "pool.ntp.org");
  configTzTime(tz, "pool.ntp.org", "time.google.com");
  for (int i = 0; i < 100 && time(nullptr) < 1700000000; i++) delay(100);
}

// ---- touch and serial ------------------------------------------------------------------------
static void touch(int x, int y) {
  if (y < BTN_Y) return;
  int b = x / BTN_W;
  if (b == 3) {                                     // restarts if anything was saved
    runSetupPortal();
    M5.Display.fillScreen(TFT_BLACK);
    drawBar();
    drawButtons();
    drawScreen();
    return;
  }
  screen = b;
  drawButtons();
  drawScreen();
}

static void screenshot() {
  static uint16_t row[W];
  Serial.printf("SHOT %d %d\n", W, H);
  for (int y = 0; y < H; y++) {
    M5.Display.readRect(0, y, W, 1, row);
    Serial.write((const uint8_t *)row, W * 2);
  }
  Serial.flush();
}

static void printStats() {
  xSemaphoreTake(lock, portMAX_DELAY);
  Serial.printf("--- %.2f, %.2f  geomagnetic %.1f  need Kp %.1f  sun %.1f deg\n", latDeg, lonDeg, geomagLat(latDeg, lonDeg),
                kpNeeded(), sunAltitude(time(nullptr)));
  Serial.printf("    Kp now %.2f  Bz %.0f  Bt %.0f  %.0f km/s  chance %d%%  map %u bytes\n", kpNow, bz, bt, speed, chance,
                (unsigned)mapLen);
  for (int i = 0; i < nFc; i++) {
    struct tm u;
    gmtime_r(&fcTime[i], &u);
    Serial.printf("    %02d %02d:00 UTC  Kp %.2f %s\n", u.tm_mday, u.tm_hour, fcKp[i], fcPredicted[i] ? "predicted" : "");
  }
  if (netError[0]) Serial.printf("--- error: %s\n", netError);
  xSemaphoreGive(lock);
}

static int fakeX = -1, fakeY = -1;
static bool clicked(int &x, int &y) {
  static char line[24];
  static int len;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      line[len] = 0;
      if (!strcmp(line, "shot")) screenshot();
      if (!strcmp(line, "stats")) printStats();
      if (!strcmp(line, "fetch")) fetchAll = true;
      if (!strncmp(line, "tap ", 4)) sscanf(line + 4, "%d %d", &fakeX, &fakeY);
      len = 0;
    } else if (len < 23) line[len++] = c;
  }
  M5.update();
  if (fakeX >= 0) { x = fakeX; y = fakeY; fakeX = -1; return true; }
  auto t = M5.Touch.getDetail();
  if (!t.wasClicked()) return false;
  x = t.x;
  y = t.y;
  return true;
}

void setup() {
  M5.begin();
  Serial.begin(115200);
  M5.Display.setRotation(1);                        // portrait on the CoreS3, as the other demos
  lock = xSemaphoreCreateMutex();
  mapJpg = (uint8_t *)bigAlloc(MAP_MAX);
  area.setPsram(true);
  area.createSprite(W, AREA_H);
  loadSettings();
  if (!connectWifi()) {
    status("Welcome", "Opening setup...");
    delay(2000);
    runSetupPortal();                               // restarts when done
  }
  if (!haveLocation) {                              // left blank in setup: guess it, change it in Setup
    status("Looking up your rough location", "ip-api.com");
    char zone[48];
    float lat, lon;
    if (!guessLocation(lat, lon, zone, sizeof zone)) runSetupPortal();
    saveSettings(lat, lon, zone);
    loadSettings();
  }
  setClock();
  xTaskCreatePinnedToCore(netTask, "net", 12288, nullptr, 1, nullptr, 0);
  M5.Display.fillScreen(TFT_BLACK);
  drawBar();
  drawButtons();
  drawScreen();
  Serial.println("aurora watch ready");
}

void loop() {
  static uint32_t lastBar, lastDraw, lastGen;
  uint32_t ms = millis();
  int x, y;
  if (clicked(x, y)) touch(x, y);
  if (ms - lastBar >= 1000) { lastBar = ms; drawBar(); }
  if (lastGen != gen || ms - lastDraw >= 60000) {   // new data, or a minute on (for "dark")
    lastGen = gen;
    lastDraw = ms;
    drawScreen();
  }
  delay(5);
}
