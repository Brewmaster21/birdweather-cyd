# BirdWeather display for the ESP32-2432S028R

Shows a BirdWeather station on the "Cheap Yellow Display". No API key is needed.

![The display in a red 3D-printed case, showing the top five species with photos](photo.jpg)

- **Page 1:** the latest bird, its photo, confidence and how long ago it was heard, then the last three other species
- **Page 2:** the top five species of the last 24 hours

Tap the screen to switch pages. It also switches by itself every 15 seconds and fetches new data every 60 seconds.

## Install (Arduino IDE 2)

Needs the **esp32** boards package by Espressif Systems, and the libraries **TFT_eSPI**, **XPT2046_Touchscreen**, **PNGdec** and **ArduinoJson** (version 7).

1. Open `BirdWeatherCYD/BirdWeatherCYD.ino`.
2. In the `config.h` tab, set your WiFi name, WiFi password and station number. The station number is at the end of your station's page address: `app.birdweather.com/stations/12345`.
3. Choose the board **ESP32 Dev Module** and your COM port, then **Upload**.

If the upload stops at "Connecting...", hold the board's **BOOT** button until it starts. If no COM port appears, install the CH340 USB driver.

## Display setup

The display chip and pins come from `User_Setup.h` in the TFT_eSPI library folder, not from this sketch. The sketch was built with these settings:

```cpp
#define ST7789_DRIVER          // some boards need ILI9341_DRIVER instead
#define TFT_WIDTH 240
#define TFT_HEIGHT 320
#define TFT_RGB_ORDER TFT_BGR
#define TFT_MISO 12
#define TFT_MOSI 13
#define TFT_SCLK 14
#define TFT_CS   15
#define TFT_DC   2
#define TFT_RST  -1
#define TFT_BL   21
#define TFT_BACKLIGHT_ON HIGH
#define LOAD_GFXFF
#define SPI_FREQUENCY 40000000
```

Updating TFT_eSPI replaces that file, so keep a copy.

If colors look like a photo negative, set `PANEL_INVERT` to `1` in `config.h`. If the picture is upside down, set `SCREEN_ROTATION` to `3`.

## Bird photos

Each species' photo is downloaded once, shrunk and kept in the board's flash, so it is still there after a power-off. Until a photo is ready, or if BirdWeather has none, a colored block is shown. The store holds roughly 50 species. When it fills up, the photos that have gone longest without being on screen are deleted first.

Keep the IDE's **Partition Scheme** on **Default 4MB with spiffs**, because the photos need that storage area.

## If there is no data

The error is shown on screen, and in the Serial Monitor at 115200 baud.

- **WiFi not connected:** check the name and password, and that the network is 2.4 GHz.
- **Station not found:** check the station number. The station must be public.

## License

[MIT](LICENSE). Bird data and photos come from [BirdWeather](https://www.birdweather.com) and are not covered by this license.
