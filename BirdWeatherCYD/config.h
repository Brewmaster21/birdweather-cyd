#pragma once

// ---- You must set these three ------------------------------------------

#define WIFI_SSID     "your-wifi-name"      // 2.4 GHz only; the ESP32 has no 5 GHz
#define WIFI_PASSWORD "your-wifi-password"

// The number in your station's page address:
//   https://app.birdweather.com/stations/12345  ->  "12345"
#define STATION_ID    "12345"

// ---- Optional ----------------------------------------------------------

#define REFRESH_SECONDS     60   // how often to ask BirdWeather for new data
#define PAGE_ROTATE_SECONDS 15   // auto-switch pages; 0 = only when tapped
#define USE_24_HOUR_CLOCK   0    // 1 = 15:04, 0 = 3:04 PM
#define BACKLIGHT           200  // 0-255
#define SCREEN_ROTATION     1    // 1 or 3 = landscape, flipped 180 degrees

#define PANEL_INVERT        0    // 1 if colors look like a photo negative
