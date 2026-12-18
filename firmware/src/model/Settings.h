#pragma once
#include <ArduinoJson.h>

#include "../config.h"

struct Settings {
  uint8_t brightness = 6;  // 0..15
  char mode[12] = "text";  // mode restored on boot
  char hostname[32] = DEFAULT_HOSTNAME;
  char timezone[64] = DEFAULT_TIMEZONE;

  struct Clock {
    bool format24h = true;
    bool seconds = true;
    char dateFormat[24] = "%a %b %d";
    // Now and then the clock makes way for the date, the weather and the
    // room's temperature, one after the other ("extras").
    uint16_t extrasEvery = 0;   // seconds, 0 = never
    bool showDate = true;
    bool showWeather = true;
    bool showIndoor = true;     // the room's temperature and humidity (with a BME280)
    bool extrasDrop = true;     // true: each drops in from the top, stays, goes back up;
                                // false: each scrolls across from the right
    uint16_t extrasPause = 3000;  // ms each stays (drop only)
  } clock;

  // Outside weather, from Open-Meteo, for the place chosen in the app.
  struct Weather {
    char place[40] = "";  // empty = no place chosen
    int32_t lat = 0;      // 1/10000 degree
    int32_t lon = 0;
    char country[3] = ""; // ISO code, e.g. "CA": picks the weather model (since 0.7)
    bool fahrenheit = false;
    // Which forecast (0.11): AUTO = GEM in Canada, else Open-Meteo's best match.
    enum Model : uint8_t { AUTO = 0, GEM = 1, BEST = 2 };
    uint8_t model = AUTO;
  } weather;

  // Brightness from the room's light (with a light sensor): `dark` in a dark
  // room, `bright` with the lights on, in between by daylight (since 0.8).
  struct AutoBrightness {
    bool enabled = false;
    uint8_t dark = 0;
    uint8_t bright = 2;
    bool instant = false;
    // The light that counts as dark and as bright, in lux (since 0.8.6). Between
    // them the level follows the light on a log scale: every tenfold step of
    // light moves it the same amount, at dawn as in daylight.
    float luxLow = 0.1f, luxHigh = 40.0f;  // follow each reading at once, no smoothing (for testing; since 0.8.6)
  } autoBrightness;

  // The Wi-Fi radio (since 0.9.0). The C3 Super Mini's antenna is weak and some
  // boards don't connect at all with a strong transmitter, so 8.5 dBm by default;
  // a change that loses the Wi-Fi goes back by itself (Network).
  struct Radio {
    uint8_t txQ = WIFI_TX_POWER;  // transmit power in 1/4 dBm (34 = 8.5 dBm)
    bool sleep = false;           // modem sleep between the router's beacons
  } radio;

  struct Night {
    bool enabled = false;
    uint16_t from = 23 * 60;  // minutes after midnight
    uint16_t to = 7 * 60;
    uint8_t brightness = 1;
  } night;
};

// Apply a partial update. Unknown keys are ignored. Returns false on bad values.
bool settingsUpdate(Settings& s, JsonObjectConst o, const char*& err);
void settingsToJson(const Settings& s, JsonObject o);
