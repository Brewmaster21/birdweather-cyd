#pragma once

// Bird photos. BirdWeather's JPEGs are progressive, which small decoders can't
// read, so this uses the PNG version. Each PNG is too big for RAM: it is saved
// to flash, shrunk to the two sizes the screen needs, then deleted. The small
// copies stay in flash, so each species is only downloaded once.

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <PNGdec.h>
#include <WiFiClientSecure.h>
#include <new>

static const int PHOTO_LARGE = 88;
static const int PHOTO_SMALL = 28;
static const char PHOTO_TEMP[] = "/download.png";

enum PhotoResult { PHOTO_OK, PHOTO_NONE, PHOTO_RETRY };

static bool photosEnabled = false;

static String photoPath(int speciesId, int size) {
  return "/" + String(speciesId) + "_" + size + ".rgb";
}

// Checking the size also rejects a file cut short by a power loss.
static bool photoFileOk(int speciesId, int size) {
  const String path = photoPath(speciesId, size);
  if (!photosEnabled || !LittleFS.exists(path)) return false;
  File f = LittleFS.open(path, "r");
  return f && f.size() == (size_t)(size * size * 2);
}

static bool havePhoto(int speciesId) {
  return photoFileOk(speciesId, PHOTO_LARGE) && photoFileOk(speciesId, PHOTO_SMALL);
}

// ---- Making room -------------------------------------------------------

// Remembers when each stored species was last on screen, so that the ones
// unseen for longest are deleted first. Saved to flash to survive a restart.
struct PhotoUse {
  int32_t id;
  uint32_t lastShown;  // UTC seconds; 0 = unknown, treated as oldest
};

static const int MAX_PHOTOS = 96;
static const size_t PHOTO_MIN_FREE = 250000;  // space for one download plus some slack
static const char PHOTO_USE_FILE[] = "/used.bin";
static PhotoUse photoUse[MAX_PHOTOS];
static int photoUseCount = 0;

static uint32_t photoNow() {
  const time_t t = time(nullptr);
  return t > 1700000000 ? (uint32_t)t : 0;
}

static PhotoUse* findPhotoUse(int speciesId) {
  for (int i = 0; i < photoUseCount; i++) {
    if (photoUse[i].id == speciesId) return &photoUse[i];
  }
  return nullptr;
}

static void savePhotoUse() {
  File f = LittleFS.open(PHOTO_USE_FILE, "w");
  if (f) f.write((const uint8_t*)photoUse, photoUseCount * sizeof(PhotoUse));
}

static void addPhotoUse(int speciesId, uint32_t lastShown) {
  PhotoUse* use = findPhotoUse(speciesId);
  if (!use && photoUseCount < MAX_PHOTOS) use = &photoUse[photoUseCount++];
  if (use) *use = {speciesId, lastShown};
}

// The stored files decide what is listed; the saved record only adds the times.
static void loadPhotoUse() {
  photoUseCount = 0;
  File root = LittleFS.open("/", "r");
  for (File f = root.openNextFile(); f; f = root.openNextFile()) {
    int id, size;
    if (sscanf(f.name(), "%d_%d.rgb", &id, &size) == 2 && size == PHOTO_LARGE) addPhotoUse(id, 0);
  }
  if (!LittleFS.exists(PHOTO_USE_FILE)) return;
  File f = LittleFS.open(PHOTO_USE_FILE, "r");
  PhotoUse saved;
  while (f && f.read((uint8_t*)&saved, sizeof(saved)) == sizeof(saved)) {
    PhotoUse* use = findPhotoUse(saved.id);
    if (use) use->lastShown = saved.lastShown;
  }
}

static bool beginPhotos() {
  photosEnabled = LittleFS.begin(true);  // formats the storage on first use
  if (photosEnabled) loadPhotoUse();
  return photosEnabled;
}

// Only updates times over six hours old, to avoid wearing out the flash.
static void notePhotosShown(const int* ids, int n) {
  const uint32_t now = photoNow();
  if (!now) return;
  bool changed = false;
  for (int i = 0; i < n; i++) {
    PhotoUse* use = findPhotoUse(ids[i]);
    if (use && now - use->lastShown > 6 * 3600) {
      use->lastShown = now;
      changed = true;
    }
  }
  if (changed) savePhotoUse();
}

static size_t photoFreeBytes() { return LittleFS.totalBytes() - LittleFS.usedBytes(); }

// Deletes the longest-unseen photos until minFree bytes are free, but never
// the species in keep[]. Returns how many were deleted.
static int makePhotoRoom(size_t minFree, const int* keep, int keepCount) {
  int deleted = 0;
  while (photoFreeBytes() < minFree || photoUseCount >= MAX_PHOTOS) {
    int oldest = -1;
    for (int i = 0; i < photoUseCount; i++) {
      bool kept = false;
      for (int k = 0; k < keepCount; k++) kept |= keep[k] == photoUse[i].id;
      if (!kept && (oldest < 0 || photoUse[i].lastShown < photoUse[oldest].lastShown)) oldest = i;
    }
    if (oldest < 0) break;
    const int id = photoUse[oldest].id;
    LittleFS.remove(photoPath(id, PHOTO_LARGE));
    LittleFS.remove(photoPath(id, PHOTO_SMALL));
    photoUse[oldest] = photoUse[--photoUseCount];
    deleted++;
    Serial.printf("photo %d: deleted to make room\n", id);
  }
  if (deleted) savePhotoUse();
  return deleted;
}

// ---- Shrinking ---------------------------------------------------------

// Averages blocks of source pixels into one output pixel, a row at a time.
struct PhotoScaler {
  int size = 0;
  int row = 0;
  bool ok = true;
  File out;
  uint32_t sum[PHOTO_LARGE][3] = {};
  uint32_t count[PHOTO_LARGE] = {};

  void flush() {
    uint16_t line[PHOTO_LARGE];
    for (int x = 0; x < size; x++) {
      const uint32_t n = count[x] ? count[x] : 1;
      const uint16_t c = ((sum[x][0] / n) & 0xF8) << 8 | ((sum[x][1] / n) & 0xFC) << 3 | (sum[x][2] / n) >> 3;
      line[x] = c << 8 | c >> 8;  // the display wants the high byte first
    }
    ok &= out.write((const uint8_t*)line, size * 2) == (size_t)(size * 2);
    memset(sum, 0, sizeof(sum));
    memset(count, 0, sizeof(count));
  }
};

struct PhotoJob {
  int side = 0, left = 0, top = 0;  // centered square crop of the source
  PhotoScaler scalers[2];
};

static int photoLine(PNGDRAW* d) {
  PhotoJob* job = (PhotoJob*)d->pUser;
  const int y = d->y - job->top;
  if (y < 0 || y >= job->side) return 1;
  const int bytes = d->iPixelType == PNG_PIXEL_TRUECOLOR_ALPHA ? 4 : 3;
  for (PhotoScaler& s : job->scalers) {
    const int row = y * s.size / job->side;
    if (row != s.row) {
      s.flush();
      s.row = row;
    }
    const uint8_t* p = d->pPixels + job->left * bytes;
    for (int x = 0; x < job->side; x++, p += bytes) {
      const int col = x * s.size / job->side;
      for (int c = 0; c < 3; c++) s.sum[col][c] += p[c];
      s.count[col]++;
    }
  }
  return 1;
}

static File photoSource;
static void* pngOpen(const char* name, int32_t* size) {
  photoSource = LittleFS.open(name, "r");
  if (!photoSource) return nullptr;
  *size = photoSource.size();
  return &photoSource;
}
static void pngClose(void*) { photoSource.close(); }
static int32_t pngRead(PNGFILE*, uint8_t* buf, int32_t len) { return photoSource.read(buf, len); }
static int32_t pngSeek(PNGFILE*, int32_t pos) { return photoSource.seek(pos); }

static PhotoResult shrinkPhoto(int speciesId) {
  PNG* png = new (std::nothrow) PNG;  // about 46 KB, so only held while decoding
  PhotoJob* job = new (std::nothrow) PhotoJob;
  PhotoResult result = PHOTO_RETRY;

  if (png && job) {
    result = PHOTO_NONE;
    if (png->open(PHOTO_TEMP, pngOpen, pngClose, pngRead, pngSeek, photoLine) == PNG_SUCCESS) {
      const int w = png->getWidth(), h = png->getHeight(), type = png->getPixelType();
      job->side = min(w, h);
      job->left = (w - job->side) / 2;
      job->top = (h - job->side) / 2;
      const bool usable = (type == PNG_PIXEL_TRUECOLOR || type == PNG_PIXEL_TRUECOLOR_ALPHA) &&
                          png->getBpp() == 8 && !png->isInterlaced() && job->side >= PHOTO_LARGE;
      if (usable) {
        const int sizes[2] = {PHOTO_LARGE, PHOTO_SMALL};
        bool ok = true;
        for (int i = 0; i < 2; i++) {
          job->scalers[i].size = sizes[i];
          job->scalers[i].out = LittleFS.open(photoPath(speciesId, sizes[i]), "w");
          ok &= (bool)job->scalers[i].out;
        }
        ok = ok && png->decode(job, 0) == PNG_SUCCESS;
        for (PhotoScaler& s : job->scalers) {
          if (ok) s.flush();
          ok &= s.ok;
          s.out.close();
        }
        if (ok && havePhoto(speciesId)) {
          result = PHOTO_OK;
        } else {
          for (int size : sizes) LittleFS.remove(photoPath(speciesId, size));
        }
      }
      png->close();
    }
  }
  delete job;
  delete png;
  return result;
}

// ---- Downloading -------------------------------------------------------

static PhotoResult downloadPhoto(int speciesId) {
  String url;
  {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(10000);
    if (!http.begin(client, "https://app.birdweather.com/api/v1/species/" + String(speciesId))) return PHOTO_RETRY;
    const int code = http.GET();
    const String payload = code == 200 ? http.getString() : String();
    http.end();
    if (code == 404) return PHOTO_NONE;
    if (code != 200) return PHOTO_RETRY;

    JsonDocument filter, doc;
    filter["species"]["pngUrl"] = true;
    if (deserializeJson(doc, payload, DeserializationOption::Filter(filter))) return PHOTO_RETRY;
    url = doc["species"]["pngUrl"].as<String>();
    if (!url.startsWith("https://")) return PHOTO_NONE;
  }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(10000);
  if (!http.begin(client, url)) return PHOTO_RETRY;
  const int code = http.GET();
  const int size = http.getSize();
  if (code == 404 || size > 200000) {
    http.end();
    return PHOTO_NONE;
  }
  if (code != 200) {
    http.end();
    return PHOTO_RETRY;
  }
  File f = LittleFS.open(PHOTO_TEMP, "w");
  const int written = f ? http.writeToStream(&f) : -1;
  f.close();
  http.end();
  return written > 0 && (size < 0 || written == size) ? PHOTO_OK : PHOTO_RETRY;
}

// keep[] lists the species on screen, whose photos must not be deleted.
static PhotoResult fetchPhoto(int speciesId, const int* keep, int keepCount) {
  makePhotoRoom(PHOTO_MIN_FREE, keep, keepCount);
  PhotoResult result = downloadPhoto(speciesId);
  if (result == PHOTO_OK) result = shrinkPhoto(speciesId);  // the connection is closed by now
  if (LittleFS.exists(PHOTO_TEMP)) LittleFS.remove(PHOTO_TEMP);
  if (result == PHOTO_OK) {
    addPhotoUse(speciesId, photoNow());
    savePhotoUse();
  }
  return result;
}
