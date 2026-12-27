// BirdWeather station display for the ESP32-2432S028R ("Cheap Yellow Display").
// Libraries: TFT_eSPI, XPT2046_Touchscreen, ArduinoJson 7, PNGdec. Edit config.h before uploading.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <time.h>

#include "config.h"
#include "photos.h"

// The display pins come from TFT_eSPI's User_Setup.h, not from this sketch.
#if TFT_MOSI != 13 || TFT_SCLK != 14 || TFT_CS != 15 || TFT_DC != 2 || TFT_BL != 21
#error "TFT_eSPI's User_Setup.h is not set up for the ESP32-2432S028R (see README)"
#endif

// Touch has its own pins, so it uses the SPI port that TFT_eSPI leaves free.
static const int TOUCH_SCK = 25, TOUCH_MISO = 39, TOUCH_MOSI = 32, TOUCH_CS_PIN = 33;

static const int MAX_RECENT = 4;
static const int MAX_TOP = 5;

struct Detection {
  int speciesId = 0;
  String name;
  String scientific;
  uint16_t color = 0;
  float confidence = 0;
  time_t when = 0;  // UTC
};

struct TopSpecies {
  int speciesId = 0;
  String name;
  uint16_t color = 0;
  int count = 0;
};

struct StationData {
  bool loaded = false;
  String name;
  int detections = 0;
  int species = 0;
  long utcOffset = 0;  // the station's offset, taken from its newest detection
  int recentCount = 0;
  Detection recent[MAX_RECENT];  // newest detection of each distinct species
  int topCount = 0;
  TopSpecies top[MAX_TOP];
};

static TFT_eSPI lcd;
static SPIClass touchSPI(HSPI);
static XPT2046_Touchscreen touch(TOUCH_CS_PIN);
static StationData station;
static String lastError;
static int page = 0;  // 0 = latest, 1 = top species
static uint32_t lastFetchMs = 0;
static uint32_t lastPageMs = 0;
static uint32_t lastTickMs = 0;
static bool wasTouched = false;
static bool photosPending = false;  // some birds on screen may lack a photo
static uint32_t photoRetryMs = 0;
static int noPhoto[16];             // species that have no usable photo
static int noPhotoCount = 0;

// Converts 0xRRGGBB to the display's 16-bit color
static constexpr uint16_t rgb(uint32_t c) {
  return ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
}

static constexpr uint16_t C_BG = rgb(0x101418);
static constexpr uint16_t C_BAR = rgb(0x1E262E);
static constexpr uint16_t C_TEXT = rgb(0xF2F5F7);
static constexpr uint16_t C_DIM = rgb(0x93A1AD);
static constexpr uint16_t C_ERROR = rgb(0xFF7A6B);

// ---- Text and time helpers ---------------------------------------------

// The built-in fonts only contain ASCII, so replace accented letters.
static String plainText(const char* s) {
  // Replacements for U+00C0 to U+00FF
  static const char map[] =
      "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
  String out;
  if (!s) return out;
  const uint8_t* p = (const uint8_t*)s;
  while (*p) {
    if (*p < 0x80) {
      out += (char)*p++;
    } else if (p[0] == 0xC3 && (p[1] & 0xC0) == 0x80) {
      out += map[p[1] & 0x3F];
      p += 2;
    } else if (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0x98 || p[2] == 0x99)) {
      out += '\'';
      p += 3;
    } else {
      out += '?';
      p++;
      while ((*p & 0xC0) == 0x80) p++;
    }
  }
  return out;
}

static uint16_t parseColor(const char* s) {
  if (!s || s[0] != '#' || strlen(s) != 7) return rgb(0x4FA3D1);
  return rgb(strtoul(s + 1, nullptr, 16));
}

// Days since 1970-01-01 for a Gregorian date
static long daysFromCivil(int y, int m, int d) {
  y -= m <= 2;
  const int era = y / 400;
  const int yoe = y - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097L + doe - 719468L;
}

// Parses "2026-12-27T15:03:55+01:00". Returns UTC, or 0 if malformed.
static time_t parseTimestamp(const char* s, long& offset) {
  int y, mo, d, h, mi, sec;
  offset = 0;
  if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
  const char* tz = s + strlen(s) - 6;  // "+01:00"; absent when the time ends in Z
  int oh, om;
  if (strlen(s) >= 25 && (*tz == '+' || *tz == '-') && sscanf(tz + 1, "%d:%d", &oh, &om) == 2) {
    offset = (oh * 3600L + om * 60L) * (*tz == '-' ? -1 : 1);
  }
  return (time_t)daysFromCivil(y, mo, d) * 86400 + h * 3600L + mi * 60L + sec - offset;
}

static bool clockIsSet() { return time(nullptr) > 1700000000; }

static String formatClock(time_t utc) {
  time_t shifted = utc + station.utcOffset;
  struct tm t;
  gmtime_r(&shifted, &t);
  char buf[12];
  if (USE_24_HOUR_CLOCK) {
    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
  } else {
    int h = t.tm_hour % 12;
    snprintf(buf, sizeof(buf), "%d:%02d %s", h ? h : 12, t.tm_min, t.tm_hour < 12 ? "AM" : "PM");
  }
  return buf;
}

static String formatAgo(time_t when) {
  if (!clockIsSet()) return formatClock(when);
  long s = (long)(time(nullptr) - when);
  if (s < 60) return "just now";
  if (s < 3600) return String(s / 60) + " min ago";
  if (s < 86400) return String(s / 3600) + " hr ago";
  return String(s / 86400) + (s < 172800 ? " day ago" : " days ago");
}

// The time if it was today, otherwise the day: "Yesterday", "Sat" or "Dec 19".
static String formatWhen(time_t when) {
  if (!clockIsSet()) return formatClock(when);
  const time_t shifted = when + station.utcOffset;
  const long days = (long)((time(nullptr) + station.utcOffset) / 86400 - shifted / 86400);
  if (days <= 0) return formatClock(when);
  if (days == 1) return "Yesterday";
  struct tm t;
  gmtime_r(&shifted, &t);
  char buf[12];
  strftime(buf, sizeof(buf), days < 7 ? "%a" : "%b %d", &t);
  return buf;
}

// ---- Drawing -----------------------------------------------------------

static String fitText(String text, int maxWidth) {
  if (lcd.textWidth(text.c_str()) <= maxWidth) return text;
  while (text.length() && lcd.textWidth((text + "...").c_str()) > maxWidth) {
    text.remove(text.length() - 1);
  }
  return text + "...";
}

static void drawMessage(const String& title, const String& detail) {
  lcd.fillScreen(C_BG);
  lcd.setTextDatum(MC_DATUM);
  lcd.setFreeFont(&FreeSansBold12pt7b);
  lcd.setTextColor(C_TEXT);
  lcd.drawString(fitText(title, 310).c_str(), 160, 105);
  lcd.setFreeFont(&FreeSans9pt7b);
  lcd.setTextColor(C_DIM);
  lcd.drawString(fitText(detail, 310).c_str(), 160, 140);
}

// The parts that change as time passes, redrawn without clearing the screen.
static void drawTimes() {
  lcd.setFreeFont(&FreeSans9pt7b);
  lcd.setTextDatum(TR_DATUM);
  if (clockIsSet() && station.recentCount) {
    lcd.setTextColor(C_TEXT);
    lcd.fillRect(232, 0, 88, 28, C_BAR);
    lcd.drawString(formatClock(time(nullptr)).c_str(), 314, 6);
  }
  if (page == 0 && station.recentCount) {
    lcd.setTextColor(C_DIM);
    lcd.fillRect(190, 99, 130, 27, C_BG);
    lcd.drawString(formatAgo(station.recent[0].when).c_str(), 314, 103);
  }
}

// Draws a photo, or a block in the species' color until the photo is ready.
static void drawPhoto(int speciesId, int size, uint16_t color, int x, int y) {
  if (!photoFileOk(speciesId, size)) {
    lcd.fillRect(x, y, size, size, color);
    return;
  }
  File f = LittleFS.open(photoPath(speciesId, size), "r");
  uint16_t line[PHOTO_LARGE];
  for (int row = 0; row < size; row++) {
    if (f.read((uint8_t*)line, size * 2) != (size_t)(size * 2)) break;
    lcd.pushImage(x, y + row, size, 1, line);
  }
}

static int recentRowY(int i) { return 131 + (i - 1) * 29; }
static int topRowY(int i) { return 33 + i * 37; }

static void drawPhotos() {
  if (page == 0) {
    for (int i = 0; i < station.recentCount; i++) {
      const Detection& d = station.recent[i];
      if (i == 0) drawPhoto(d.speciesId, PHOTO_LARGE, d.color, 6, 34);
      else drawPhoto(d.speciesId, PHOTO_SMALL, d.color, 6, recentRowY(i));
    }
  } else {
    for (int i = 0; i < station.topCount; i++) {
      const TopSpecies& t = station.top[i];
      drawPhoto(t.speciesId, PHOTO_SMALL, t.color, 6, topRowY(i) + 4);
    }
  }
}

// Beside the large photo: big if it fits, otherwise smaller or on two lines.
static void drawLatestName(const String& name) {
  const int x = 102, width = 212;
  lcd.setFreeFont(&FreeSansBold18pt7b);
  if (lcd.textWidth(name.c_str()) <= width) {
    lcd.drawString(name.c_str(), x, 41);
    return;
  }
  lcd.setFreeFont(&FreeSansBold12pt7b);
  if (lcd.textWidth(name.c_str()) <= width) {
    lcd.drawString(name.c_str(), x, 46);
    return;
  }
  int split = name.lastIndexOf(' ');
  while (split > 0 && lcd.textWidth(name.substring(0, split).c_str()) > width) {
    split = name.lastIndexOf(' ', split - 1);
  }
  if (split <= 0) {
    lcd.drawString(fitText(name, width).c_str(), x, 46);
    return;
  }
  lcd.drawString(name.substring(0, split).c_str(), x, 34);
  lcd.drawString(fitText(name.substring(split + 1), width).c_str(), x, 57);
}

static void drawLatestPage() {
  if (!station.recentCount) {
    lcd.setTextDatum(MC_DATUM);
    lcd.setFreeFont(&FreeSans9pt7b);
    lcd.setTextColor(C_DIM);
    lcd.drawString("No detections yet", 160, 120);
    return;
  }

  const Detection& d = station.recent[0];
  lcd.setTextDatum(TL_DATUM);
  lcd.setTextColor(C_TEXT);
  drawLatestName(d.name);

  lcd.setFreeFont(&FreeSansOblique9pt7b);
  lcd.setTextColor(C_DIM);
  lcd.drawString(fitText(d.scientific, 212).c_str(), 102, 81);

  lcd.setFreeFont(&FreeSans9pt7b);
  lcd.setTextColor(C_TEXT);
  lcd.drawString((String(lroundf(d.confidence * 100)) + "% sure").c_str(), 102, 103);

  lcd.drawFastHLine(0, 126, 320, C_BAR);
  for (int i = 1; i < station.recentCount; i++) {
    const Detection& r = station.recent[i];
    const int y = recentRowY(i) + 7;
    lcd.setTextDatum(TL_DATUM);
    lcd.setTextColor(C_TEXT);
    lcd.drawString(fitText(r.name, 190).c_str(), 42, y);
    lcd.setTextDatum(TR_DATUM);
    lcd.setTextColor(C_DIM);
    lcd.drawString(formatWhen(r.when).c_str(), 314, y);
  }
}

static void drawTopPage() {
  if (!station.topCount) {
    lcd.setTextDatum(MC_DATUM);
    lcd.setFreeFont(&FreeSans9pt7b);
    lcd.setTextColor(C_DIM);
    lcd.drawString("Nothing heard in 24 hours", 160, 120);
    return;
  }

  int most = 1;
  for (int i = 0; i < station.topCount; i++) most = max(most, station.top[i].count);

  lcd.setFreeFont(&FreeSans9pt7b);
  for (int i = 0; i < station.topCount; i++) {
    const TopSpecies& t = station.top[i];
    const int y = topRowY(i);
    lcd.setTextDatum(TL_DATUM);
    lcd.setTextColor(C_TEXT);
    lcd.drawString(fitText(t.name, 215).c_str(), 42, y + 4);
    lcd.setTextDatum(TR_DATUM);
    lcd.setTextColor(C_DIM);
    lcd.drawString(String(t.count).c_str(), 314, y + 4);
    lcd.fillRect(42, y + 26, 272, 6, C_BAR);
    lcd.fillRect(42, y + 26, max(2, (int)(272L * t.count / most)), 6, t.color);
  }
}

static void drawScreen() {
  if (!station.loaded) {
    drawMessage(lastError.length() ? "Can't load birds" : "Loading...", lastError);
    return;
  }

  lcd.fillScreen(C_BG);
  lcd.fillRect(0, 0, 320, 28, C_BAR);
  lcd.setFreeFont(&FreeSansBold9pt7b);
  lcd.setTextDatum(TL_DATUM);
  lcd.setTextColor(C_TEXT);
  const String title = page == 0 ? station.name : String("Top species, 24 hours");
  if (lcd.textWidth(title.c_str()) > 226) lcd.setFreeFont(&FreeSans9pt7b);
  if (lcd.textWidth(title.c_str()) > 226) lcd.setTextFont(2);  // the smallest readable font
  lcd.drawString(fitText(title, 226).c_str(), 6, 6);

  if (page == 0) drawLatestPage();
  else drawTopPage();
  drawPhotos();
  drawTimes();

  lcd.fillRect(0, 218, 320, 22, C_BAR);
  lcd.setFreeFont(&FreeSans9pt7b);
  lcd.setTextDatum(TL_DATUM);
  if (lastError.length()) {
    lcd.setTextColor(C_ERROR);
    lcd.drawString(fitText("Old data: " + lastError, 308).c_str(), 6, 221);
  } else {
    lcd.setTextColor(C_DIM);
    String s = String(station.detections) + " calls, " + station.species + " species in 24 hours";
    lcd.drawString(fitText(s, 308).c_str(), 6, 221);
  }
}

// ---- BirdWeather -------------------------------------------------------

// Sends a GraphQL request and parses the reply. Returns "" or a short error.
static String postQuery(const String& body, JsonDocument& doc) {
  String payload;
  {
    // Certificate checking is off: only public data is read and no secrets are
    // sent, and it avoids breaking when the site's certificate authority changes.
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(15000);
    if (!http.begin(client, "https://app.birdweather.com/graphql")) return "Can't start request";
    http.addHeader("Content-Type", "application/json");
    const int code = http.POST(body);
    if (code == 200) payload = http.getString();
    http.end();
    if (code == 404) return "Station " STATION_ID " not found";
    if (code < 0) return "Can't reach BirdWeather";
    if (code != 200) return "BirdWeather error " + String(code);
  }  // the TLS buffers are freed here, before parsing

  const DeserializationError err = deserializeJson(doc, payload);
  if (err) return String("Bad reply: ") + err.c_str();
  if (doc["data"]["station"].isNull()) {
    const char* msg = doc["errors"][0]["message"];
    return msg ? plainText(msg) : String("Station " STATION_ID " not found");
  }
  return "";
}

static bool inRecent(int speciesId) {
  for (int i = 0; i < station.recentCount; i++) {
    if (station.recent[i].speciesId == speciesId) return true;
  }
  return false;
}

// Adds the newest detection of each species not listed yet. One bird often
// triggers many detections in a row. Returns the time of the oldest one read.
static time_t addDetections(JsonArray nodes) {
  time_t oldest = 0;
  for (JsonObject d : nodes) {
    long offset;
    oldest = parseTimestamp(d["timestamp"], offset);
    const int id = d["species"]["id"].as<int>();
    if (station.recentCount == MAX_RECENT || inRecent(id)) continue;

    if (station.recentCount == 0) station.utcOffset = offset;
    Detection& out = station.recent[station.recentCount++];
    out.when = oldest;
    out.speciesId = id;
    out.name = plainText(d["species"]["commonName"]);
    out.scientific = plainText(d["species"]["scientificName"]);
    out.color = parseColor(d["species"]["color"]);
    out.confidence = d["confidence"] | 0.0f;
  }
  return oldest;
}

#define DETECTION_FIELDS \
  "{pageInfo{endCursor hasNextPage} nodes{timestamp confidence species{id commonName scientificName color}}}"

// Fills `station`. Returns an empty string, or a short error message.
static String fetchStation() {
  if (WiFi.status() != WL_CONNECTED) return "WiFi not connected";

  JsonDocument doc;
  const String error = postQuery(
      "{\"query\":\"query($id:ID!,$p:InputDuration){station(id:$id){name "
      "counts(period:$p){detections species} "
      "topSpecies(limit:5,period:$p){count species{id commonName color}} "
      "detections(first:20)" DETECTION_FIELDS "}}\","
      "\"variables\":{\"id\":\"" STATION_ID "\",\"p\":{\"count\":24,\"unit\":\"hour\"}}}", doc);
  if (error.length()) return error;

  JsonObject s = doc["data"]["station"];
  station.name = plainText(s["name"]);
  station.detections = s["counts"]["detections"] | 0;
  station.species = s["counts"]["species"] | 0;

  station.topCount = 0;
  for (JsonObject t : s["topSpecies"].as<JsonArray>()) {
    if (station.topCount == MAX_TOP) break;
    TopSpecies& out = station.top[station.topCount++];
    out.speciesId = t["species"]["id"].as<int>();
    out.name = plainText(t["species"]["commonName"]);
    out.color = parseColor(t["species"]["color"]);
    out.count = t["count"] | 0;
  }

  Detection previous[MAX_RECENT];
  const int previousCount = station.recentCount;
  for (int i = 0; i < previousCount; i++) previous[i] = station.recent[i];
  station.recentCount = 0;
  const time_t oldest = addDetections(s["detections"]["nodes"]);

  // Birds listed last time are still the next most recent, provided this reply
  // reaches back to the previous one. After a long WiFi outage it may not.
  if (previousCount && oldest && oldest <= previous[0].when) {
    for (int i = 0; i < previousCount && station.recentCount < MAX_RECENT; i++) {
      if (!inRecent(previous[i].speciesId)) station.recent[station.recentCount++] = previous[i];
    }
  }

  // Otherwise look further back, in case one noisy bird filled the whole reply.
  JsonObject info = s["detections"]["pageInfo"];
  String cursor = info["endCursor"].as<String>();
  bool more = info["hasNextPage"] | false;
  for (int i = 0; i < 5 && more && station.recentCount < MAX_RECENT; i++) {
    const String body =
        "{\"query\":\"query($id:ID!,$a:String){station(id:$id){"
        "detections(first:100,after:$a)" DETECTION_FIELDS "}}\","
        "\"variables\":{\"id\":\"" STATION_ID "\",\"a\":\"" + cursor + "\"}}";
    if (postQuery(body, doc).length()) break;  // show what there is, retry next time
    JsonObject d = doc["data"]["station"]["detections"];
    addDetections(d["nodes"]);
    cursor = d["pageInfo"]["endCursor"].as<String>();
    more = d["pageInfo"]["hasNextPage"] | false;
    Serial.printf("looked further back: %d species\n", station.recentCount);
  }

  station.loaded = true;
  photosPending = photosEnabled;
  return "";
}
static void refresh() {
  lastError = fetchStation();
  Serial.printf("fetch: %s, %d recent, free heap %u\n", lastError.length() ? lastError.c_str() : "ok", station.recentCount,
                (unsigned)ESP.getFreeHeap());
  lastFetchMs = millis();
  drawScreen();
}

// Fetches at most one missing photo, so taps are still noticed in between.
static void loadNextPhoto() {
  int ids[MAX_RECENT + MAX_TOP];
  int n = 0;
  for (int i = 0; i < station.recentCount; i++) ids[n++] = station.recent[i].speciesId;
  for (int i = 0; i < station.topCount; i++) ids[n++] = station.top[i].speciesId;
  notePhotosShown(ids, n);

  for (int i = 0; i < n; i++) {
    bool skip = ids[i] <= 0;
    for (int j = 0; j < min(noPhotoCount, 16); j++) skip |= noPhoto[j] == ids[i];
    if (skip || havePhoto(ids[i])) continue;

    const uint32_t start = millis();
    const PhotoResult result = fetchPhoto(ids[i], ids, n);
    Serial.printf("photo %d: %s, %u ms, free heap %u\n", ids[i],
                  result == PHOTO_OK ? "ok" : result == PHOTO_NONE ? "none" : "will retry",
                  (unsigned)(millis() - start), (unsigned)ESP.getFreeHeap());
    if (result == PHOTO_OK) drawPhotos();
    if (result == PHOTO_NONE) noPhoto[noPhotoCount++ % 16] = ids[i];
    photoRetryMs = millis() + (result == PHOTO_RETRY ? 30000 : 0);
    return;
  }
  photosPending = false;
}

// ---- Main --------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  lcd.init();
  lcd.setRotation(SCREEN_ROTATION);
  lcd.invertDisplay(PANEL_INVERT);
  analogWrite(TFT_BL, BACKLIGHT);
  touchSPI.begin(TOUCH_SCK, TOUCH_MISO, TOUCH_MOSI, TOUCH_CS_PIN);
  touch.begin(touchSPI);
  drawMessage("Connecting to WiFi", WIFI_SSID);

  if (!beginPhotos()) Serial.println("no flash storage, photos are off");

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(100);

  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  drawMessage("Loading...", "Station " STATION_ID);
  refresh();
  lastPageMs = millis();
}

void loop() {
  const uint32_t now = millis();

  // After an error, retry sooner than the normal interval.
  const uint32_t interval = lastError.length() ? min(15, REFRESH_SECONDS) : REFRESH_SECONDS;
  if (now - lastFetchMs >= interval * 1000UL) refresh();

  const bool touched = touch.touched();
  const bool tapped = touched && !wasTouched;
  wasTouched = touched;

  const bool rotate = PAGE_ROTATE_SECONDS > 0 && now - lastPageMs >= PAGE_ROTATE_SECONDS * 1000UL;
  if (station.loaded && (tapped || rotate)) {
    page = 1 - page;
    lastPageMs = now;
    drawScreen();
  }

  if (station.loaded && now - lastTickMs >= 10000) {
    lastTickMs = now;
    drawTimes();
  }

  if (photosPending && WiFi.status() == WL_CONNECTED && (int32_t)(millis() - photoRetryMs) >= 0) loadNextPhoto();

  delay(20);
}
