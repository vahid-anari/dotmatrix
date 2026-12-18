#include "App.h"

#include <LittleFS.h>
#include <WiFi.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

#include "animations/Registry.h"
#include "display/Overlay.h"
#include "display/Sprites.h"
#include "display/Effects.h"
#include "model/EventLog.h"
#include "model/JsonUtil.h"
#include "net/WebServer.h"
#include "net/OtaProgress.h"
#include "storage/Storage.h"

App app;

// After a firmware update the new image starts "pending". Tell the core not to
// accept it straight away: App::loop() accepts it once it has run properly for
// a while (online with the web server up). If it crashes or the watchdog fires
// before that, the bootloader goes back to the previous firmware by itself.
extern "C" bool verifyRollbackLater() { return true; }
static const uint32_t OTA_ACCEPT_ONLINE_MS = 30000;      // online this long → keep
static const uint32_t OTA_ACCEPT_ANYWAY_MS = 5UL * 60000;  // or just healthy this long

static const uint32_t PREVIEW_TIMEOUT_MS = 10UL * 60 * 1000;

static const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    default: return "other";
  }
}

// ------------------------------------------------------------------ Off mode

void OffMode::begin(App& app) { app.display.setPower(false); }
void OffMode::end(App& app) { app.display.setPower(true); }

// --------------------------------------------------------------------- Setup

void App::begin() {
  Serial.begin(115200);
  _resetReason = resetReasonName(esp_reset_reason());
  LOG("dotmatrix %s starting (last reset: %s)", FW_VERSION, _resetReason);

  _led.begin();
  display.begin();
  OtaProgress::draw = [](int8_t p) { app.drawOta(p); };

  Storage::begin();
  Storage::loadSettings(settings);
  Storage::loadPlaylist(textMode.items, textMode.playlistName, sizeof(textMode.playlistName));
  display.setBrightness(settings.brightness);
  sensors.begin();
  SensorLog::begin();
  EventLog::begin();

  network.onOnline(&App::onOnline);
  network.begin(settings);
  WebServer::begin();

  Mode* m = findMode(settings.mode);
  setMode(m ? m : &textMode, false);

  esp_ota_img_states_t ota;
  if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &ota) == ESP_OK &&
      ota == ESP_OTA_IMG_PENDING_VERIFY) {
    _otaPendingVerify = true;
    LOG("ota: new firmware on trial; it is kept once it has run for a while");
  }

  // Watchdog: if loop() stalls for 10 s, reboot; state is restored from flash.
  // Armed last, because formatting LittleFS on first boot takes a few seconds.
  esp_task_wdt_config_t wdt = {WATCHDOG_TIMEOUT_MS, 0, true};
  if (esp_task_wdt_reconfigure(&wdt) != ESP_OK) esp_task_wdt_init(&wdt);
  esp_task_wdt_add(nullptr);
}

void App::onOnline() {
  // Show where to find the device, once after it starts (not again after the
  // Wi-Fi comes back: the address hasn't changed, and the app finds it anyway).
  static bool shown = false;
  if (!shown) {
    shown = true;
    char msg[64];
    snprintf(msg, sizeof(msg), "%s.local  %s", app.settings.hostname, WiFi.localIP().toString().c_str());
    app.showNotice(msg, true);
  }
  app._stateChanged = true;
}

// ---------------------------------------------------------------------- Loop

void App::loop() {
  esp_task_wdt_reset();

  network.loop();
  weather.loop(settings, network.online(), millis());
  handleEvents();
  // Read the clock *after* handling messages: handlers store fresh millis()
  // values, and `now - thatValue` must never go negative (it would wrap).
  uint32_t now = millis();

  if (timerMode.update(now)) {
    LOG("timer: done");
    _stateChanged = true;
    // Time's up: show it, whatever was on the display (but leave a firmware
    // upload alone; the countdown result is kept either way).
    if (!WebServer::otaInProgress()) {
      if (textMode.previewing()) endPreview();
      _modeBeforePreview = nullptr;
      bool wasNotice = _noticeActive;
      _noticeActive = false;
      if (_mode == &timerMode && wasNotice) {
        _mode->end(*this);  // a notice was on top: redraw from a clean start
        _mode->begin(*this);
      }
      setMode(&timerMode, false);
    }
  }

  if (WebServer::otaInProgress() || OtaProgress::percent >= 0) {
    // A firmware upload: how far it has got instead of the mode (since 0.8.7;
    // before, the display just stood still).
    if (OtaProgress::percent != _otaShown) drawOta(OtaProgress::percent);
  } else if (OtaProgress::failed) {
    OtaProgress::failed = false;
    _otaShown = -1;
    showNotice("Update failed");  // then back to the mode
  } else if (_noticeActive) {
    updateNotice();
  } else if (needsSetupNotice()) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Setup: join Wi-Fi %s  password %s  then open 192.168.4.1",
             network.apName(), SETUP_AP_PASSWORD);
    showNotice(msg);
  } else if (_mode) {
    _mode->loop(*this, now);
  }

  if (textMode.previewing() && now - _previewStarted >= PREVIEW_TIMEOUT_MS) endPreview();

  if (_otaPendingVerify && ((network.online() && now >= OTA_ACCEPT_ONLINE_MS) || now >= OTA_ACCEPT_ANYWAY_MS)) {
    esp_ota_mark_app_valid_cancel_rollback();
    _otaPendingVerify = false;
    LOG("ota: new firmware accepted");
  }

  sensors.loop(now);
  readChip(now);
  logSensors();
  SensorLog::loop(now);
  {
    uint8_t tx;
    bool sl;
    if (network.radioReverted(tx, sl)) {  // the new radio setting lost the Wi-Fi
      settings.radio.txQ = tx;
      settings.radio.sleep = sl;
      markDirty(true, false);
      sendSettings(0);
      EventLog::add(time(nullptr), EventLog::RADIO_REVERTED, tx, sl, 0);
    }
  }
  checkBrightness(now);
  saveIfDue(now);
  updateLed();

  // The light and the brightness every second to the app (since 0.8.6), between
  // the full state every few seconds.
  if (now - _lastSensors >= 1000) {
    _lastSensors = now;
    broadcastSensors();
  }
  if (_stateChanged || now - _lastState >= STATE_BROADCAST_MS) {
    _stateChanged = false;
    _lastState = now;
    broadcastState();
  }
  if (now - _lastCleanup >= 1000) {
    _lastCleanup = now;
    WebServer::cleanup();
  }

  if (WebServer::rebootRequested() && !_rebootAt) {
    _rebootAt = now + 800;
    _rebootWhy = WebServer::rebootForUpdate() ? EventLog::UPDATE : EventLog::NEW_WIFI;
  }
  // The restart is logged once the clock is set (it isn't, just after starting).
  if (!_restartLogged && timeValid()) {
    _restartLogged = true;
    EventLog::add(time(nullptr) - millis() / 1000, EventLog::RESTART, EventLog::startReason(), 0);
  }
  // The sensor log ran out of room (once a start): shown under History → Events.
  if (!_storageFullLogged && SensorLog::storageFull() && timeValid()) {
    _storageFullLogged = true;
    EventLog::add(time(nullptr), EventLog::STORAGE_FULL, 0, 0);
  }
  if (_rebootAt && (int32_t)(now - _rebootAt) >= 0) {
    EventLog::noteRestart((EventLog::Restart)_rebootWhy);
    SensorLog::flush();
    if (_settingsDirty) Storage::saveSettings(settings);
    if (_playlistDirty) Storage::savePlaylist(textMode.items, textMode.playlistName);
    LOG("rebooting");
    delay(100);
    ESP.restart();
  }
}

// --------------------------------------------------------------------- Modes

Mode* App::findMode(const char* id) {
  Mode* modes[] = {&textMode, &clockMode, &offMode, &stopwatchMode, &timerMode};
  for (Mode* m : modes)
    if (strcmp(m->id(), id) == 0) return m;
  return nullptr;
}

void App::setMode(Mode* m, bool persist) {
  if (_mode == m) return;
  if (_mode) _mode->end(*this);
  _mode = m;
  LOG("mode: %s", m->id());
  _mode->begin(*this);
  if (persist && strcmp(settings.mode, m->id()) != 0) {
    strlcpy(settings.mode, m->id(), sizeof(settings.mode));
    markDirty(true, false);
  }
  _stateChanged = true;
}

// "Update 37%" while a firmware upload runs, "Restart" once it's in (since 0.8.7).
void App::drawOta(int8_t percent) {
  _otaShown = percent;
  if (percent < 0) return;
  char text[16];
  if (percent >= 100)
    strlcpy(text, "Restart", sizeof(text));
  else
    snprintf(text, sizeof(text), "Update %d%%", percent);
  Frame f;
  display.drawText(f, text, Align::Center);
  display.setPower(true);
  display.setBrightness(brightnessFor(-1));
  display.push(f);
}

void App::showNotice(const char* text, bool fast) {
  _notice = Item();
  strlcpy(_notice.text, text, sizeof(_notice.text));
  _notice.effectIn = _notice.effectOut = effectIndex("scroll_left");
  _notice.speedIn = _notice.speedOut = fast ? 30 : 40;
  _notice.pause = 0;
  display.setPower(true);
  display.setBrightness(brightnessFor(-1));
  display.playText(_notice);
  _noticeActive = true;
}

// Only a device that has never been set up interrupts its mode with setup
// instructions. One with a saved network that is down (e.g. the router is still
// booting after a power cut) keeps showing its playlist while it retries.
bool App::needsSetupNotice() const {
  return network.setupActive() && !network.hasCredentials() && WebServer::clientCount() == 0;
}

void App::updateNotice() {
  if (!display.animate()) return;
  _noticeActive = false;
  if (needsSetupNotice()) return;  // the next setup message follows right away
  // Hand the display back to the current mode from a clean start
  // (this also switches the panel off again in off mode).
  if (_mode) {
    _mode->end(*this);
    _mode->begin(*this);
  }
}

// ---------------------------------------------------------------- Sensor log

// One row a minute, on the minute, while the clock is set and a sensor answers.
// The ESP32's own temperature (since 0.9.0): the chip, not the room; it runs
// well above the room with the radio on. Read every 5 s, the lowest and highest
// kept since the start.
void App::readChip(uint32_t now) {
  if (_lastChip && now - _lastChip < 5000) return;
  _lastChip = now ? now : 1;
  float c = temperatureRead();
  if (isnan(c) || c < -40 || c > 125) return;
  _chipC = c;
  if (isnan(_chipMin) || c < _chipMin) _chipMin = c;
  if (isnan(_chipMax) || c > _chipMax) _chipMax = c;
}

void App::logSensors() {
  if (!timeValid() || !(sensors.lightValid() || sensors.climateValid())) return;
  time_t t = time(nullptr);
  time_t minute = t - t % SensorLog::EVERY_S;
  if (minute == _lastLogRow) return;
  _lastLogRow = minute;
  SensorLog::Row r;
  r.time = minute;
  r.lux = sensors.lightValid() ? sensors.lux() : NAN;
  r.temp100 = sensors.climateValid() ? (int16_t)lroundf(sensors.tempC() * 100) : INT16_MIN;
  r.hum100 = sensors.climateValid() && sensors.hasHumidity() ? (uint16_t)lroundf(sensors.humidity() * 100) : 0xFFFF;
  r.pres10 = sensors.climateValid() ? (uint16_t)constrain(lroundf((sensors.pressureHPa() - 500) * 10), 0, 0xFFFE) : 0xFFFF;
  r.outdoor10 = INT16_MIN;
  Weather::Now w;
  if (weather.current(w, millis())) {
    float c = w.temp10 / 10.0f;
    if (settings.weather.fahrenheit) c = (c - 32) * 5 / 9;
    r.outdoor10 = (int16_t)lroundf(c * 10);
  }
  r.brightness = display.power() ? display.brightness() : 0xFF;
  r.mode = SensorLog::modeIndex(_mode ? _mode->id() : "");
  r.chipC = isnan(_chipC) ? INT8_MIN : (int8_t)lroundf(_chipC);
  SensorLog::add(r);
}

// ---------------------------------------------------------------- Brightness

bool App::timeValid() const { return time(nullptr) > 1700000000; }  // after Nov 2023

bool App::nightActive() const {
  if (!settings.night.enabled || !timeValid()) return false;
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  uint16_t m = lt.tm_hour * 60 + lt.tm_min;
  uint16_t from = settings.night.from, to = settings.night.to;
  return from <= to ? (m >= from && m < to) : (m >= from || m < to);  // may wrap midnight
}

bool App::autoActive() const {
  return settings.autoBrightness.enabled && sensors.lightValid() && _autoLevel != 255;
}

// Automatic brightness. The light goes through a few seconds' smoothing; the
// level it calls for (on a log scale between `dark` at 0 lx and `bright` at
// 40 lx or more, the room lamp behind the case's small window) must hold for
// 3 s, and the display then moves to it a step a second, so a passing shadow
// or a hand changes nothing.
void App::updateAutoBrightness(uint32_t now) {
  if (!settings.autoBrightness.enabled || !sensors.lightValid()) {
    _autoLevel = 255;
    _luxSmooth = -1;
    return;
  }
  if (now - _autoLastSample < 1000) return;
  _autoLastSample = now;
  float lux = sensors.lux();
  const auto& a = settings.autoBrightness;
  // Instant (for testing): each reading as it is, and the display goes there at once.
  _luxSmooth = (_luxSmooth < 0 || a.instant) ? lux : _luxSmooth + 0.25f * (lux - _luxSmooth);
  // Log scale between the two lights (0.8.6; before, log(1 + lux) up to 40 lx,
  // which left almost nothing to changes below 1 lx, like dawn).
  float f = _luxSmooth <= a.luxLow ? 0.0f
            : constrain(log10f(_luxSmooth / a.luxLow) / log10f(a.luxHigh / a.luxLow), 0.0f, 1.0f);
  uint8_t want = (uint8_t)lroundf(a.dark + f * ((int)a.bright - (int)a.dark));
  if (_autoLevel == 255 || a.instant) {  // just switched on, or instant: go there at once
    _autoLevel = _autoWant = want;
    return;
  }
  if (want != _autoWant) {
    _autoWant = want;
    _autoWantSince = now;
  }
  if (_autoLevel != _autoWant && now - _autoWantSince >= 3000 && now - _autoLastStep >= 1000) {
    _autoLevel += _autoWant > _autoLevel ? 1 : -1;
    _autoLastStep = now;
  }
}

uint8_t App::brightnessFor(int8_t itemBrightness) const {
  uint8_t b = itemBrightness >= 0 ? itemBrightness : autoActive() ? _autoLevel : settings.brightness;
  if (nightActive()) b = min<uint8_t>(b, settings.night.brightness);
  return b;
}

void App::checkBrightness(uint32_t now) {
  updateAutoBrightness(now);
  // Every second with automatic brightness, else every 15 s (night starting).
  if (now - _lastBrightnessCheck < (autoActive() ? 1000UL : 15000UL) && _appliedBase != 255) return;
  _lastBrightnessCheck = now;
  uint8_t base = brightnessFor(-1);
  if (base != _appliedBase) {
    _appliedBase = base;
    display.setBrightness(base);
    _stateChanged = true;
  }
}

// -------------------------------------------------------------------- Saving

void App::markDirty(bool s, bool p) {
  if (!_settingsDirty && !_playlistDirty) _dirtySince = millis();
  _settingsDirty |= s;
  _playlistDirty |= p;
}

void App::saveIfDue(uint32_t now) {
  if (!(_settingsDirty || _playlistDirty) || now - _dirtySince < SAVE_DEBOUNCE_MS) return;
  if (_settingsDirty) Storage::saveSettings(settings);
  if (_playlistDirty) Storage::savePlaylist(textMode.items, textMode.playlistName);
  _settingsDirty = _playlistDirty = false;
}

void App::updateLed() {
  if (network.setupActive())
    _led.blink(150, 150);
  else if (!network.online())
    _led.blink(80, 1500);
  else if (WebServer::clientCount() > 0)
    _led.on();
  else
    _led.off();
}

// ------------------------------------------------------------------ Protocol

void App::handleEvents() {
  WebServer::Event ev;
  // A few per loop, so a burst of messages can't starve the display.
  for (int i = 0; i < 4 && WebServer::poll(ev); i++) {
    switch (ev.kind) {
      case WebServer::EventKind::Connected:
        LOG("ws: client %u connected", (unsigned)ev.client);
        sendHello(ev.client);
        _stateChanged = true;
        break;
      case WebServer::EventKind::Disconnected:
        LOG("ws: client %u disconnected", (unsigned)ev.client);
        if (textMode.previewing() && ev.client == _previewClient) endPreview();
        break;
      case WebServer::EventKind::Message:
        handleMessage(ev.client, ev.data, ev.len);
        free(ev.data);
        break;
    }
  }
}

void App::ack(uint32_t client, int id, bool ok, const char* error) {
  JsonDocument doc;
  doc["evt"] = "ack";
  doc["id"] = id;
  doc["ok"] = ok;
  if (error) doc["error"] = error;
  WebServer::send(client, doc);
}

void App::sendHello(uint32_t client) {
  JsonDocument doc;
  doc["evt"] = "hello";
  doc["proto"] = PROTO_VERSION;
  doc["fw"] = FW_VERSION;
  doc["name"] = settings.hostname;
  doc["max_items"] = MAX_ITEMS;
  doc["max_text"] = MAX_TEXT;
  JsonArray fx = doc["effects"].to<JsonArray>();
  for (uint8_t i = 0; i < effectCount(); i++) fx.add(effectAt(i).id);
  JsonArray an = doc["animations"].to<JsonArray>();
  for (uint8_t i = 0; i < animationCount(); i++) an.add(animationId(i));
  JsonArray ov = doc["overlays"].to<JsonArray>();
  for (uint8_t i = 0; i < overlayCount(); i++) ov.add(overlayId(i));
  JsonArray sp = doc["sprites"].to<JsonArray>();
  for (size_t i = 0; i < spriteCount(); i++) sp.add(spriteAt(i).id);
  JsonArray md = doc["modes"].to<JsonArray>();
  for (const char* m : {"text", "clock", "off", "stopwatch", "timer"}) md.add(m);
  WebServer::send(client, doc);
  sendSettings(client);
}

void App::fillState(JsonDocument& doc) {
  doc["evt"] = "state";
  doc["mode"] = _mode ? _mode->id() : "";
  doc["playlist"] = textMode.playlistName;
  doc["items"] = textMode.items.size();
  doc["index"] = textMode.index();
  doc["previewing"] = textMode.previewing();
  char tbuf[24] = "";
  if (timeValid()) {
    time_t t = time(nullptr);
    struct tm lt;
    localtime_r(&t, &lt);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &lt);
  }
  if (tbuf[0])
    doc["time"] = tbuf;
  else
    doc["time"] = nullptr;
  doc["brightness"] = display.brightness();
  doc["auto_brightness"] = autoActive();  // since 0.8: the brightness follows the light now
  doc["night"] = nightActive();
  doc["wifi"] = network.online() ? "online" : (network.setupActive() ? "setup" : "connecting");
  doc["ip"] = network.ip();
  doc["rssi"] = network.rssi();
  doc["uptime"] = millis() / 1000;
  doc["free_heap"] = ESP.getFreeHeap();
  doc["min_free_heap"] = ESP.getMinFreeHeap();
  doc["heap_size"] = ESP.getHeapSize();  // since 0.9.0, with the chip and storage below
  doc["fs_used"] = LittleFS.usedBytes();
  doc["fs_total"] = LittleFS.totalBytes();
  // The sensor log's storage (0.10.0): its own partition after a USB flash with
  // the new partition table, else shared with the above.
  doc["log_used"] = SensorLog::bytesUsed();
  doc["log_total"] = SensorLog::bytesTotal();
  doc["log_partition"] = SensorLog::ownPartition();
  if (!isnan(_chipC)) {
    JsonObject chip = doc["chip"].to<JsonObject>();
    chip["c"] = roundf(_chipC * 10) / 10.0;
    chip["min"] = roundf(_chipMin * 10) / 10.0;
    chip["max"] = roundf(_chipMax * 10) / 10.0;
  }
  doc["last_reset"] = _resetReason;
  uint32_t now = millis();
  JsonObject sw = doc["stopwatch"].to<JsonObject>();
  sw["ms"] = stopwatchMode.ms(now);
  sw["running"] = stopwatchMode.running();
  JsonObject tm = doc["timer"].to<JsonObject>();
  tm["remaining_ms"] = timerMode.remaining(now);
  tm["total_ms"] = timerMode.total();
  tm["running"] = timerMode.running();
  tm["done"] = timerMode.done();
  Weather::Now w;
  if (weather.current(w, now)) {
    JsonObject wo = doc["weather"].to<JsonObject>();
    wo["temp"] = w.temp10 / 10.0;
    wo["units"] = settings.weather.fahrenheit ? "f" : "c";
    wo["code"] = w.code;
    wo["text"] = Weather::describe(w.code);
    wo["age"] = (now - w.at) / 1000;
  }
  // Sensors that are fitted and have answered; values rounded for the app.
  if (sensors.lightValid() || sensors.climateValid()) fillSensors(doc["sensors"].to<JsonObject>());
}

void App::fillSensors(JsonObject so) {
  float l = sensors.lux();  // two decimals below 1 lx (dawn), one below 10
  if (sensors.lightValid()) so["lux"] = l < 1 ? roundf(l * 100) / 100.0 : l < 10 ? roundf(l * 10) / 10.0 : roundf(l);
  if (sensors.climateValid()) {
    so["temp"] = roundf(sensors.tempC() * 10) / 10.0;
    if (sensors.hasHumidity()) so["humidity"] = roundf(sensors.humidity());
    so["pressure"] = roundf(sensors.pressureHPa() * 10) / 10.0;
  }
}

void App::broadcastSensors() {
  if (WebServer::clientCount() == 0 || !(sensors.lightValid() || sensors.climateValid())) return;
  JsonDocument doc;
  doc["evt"] = "sensors";
  fillSensors(doc["sensors"].to<JsonObject>());
  doc["brightness"] = display.brightness();
  WebServer::broadcast(doc);
}

void App::broadcastState() {
  JsonDocument doc;
  fillState(doc);
  WebServer::broadcast(doc);

  // Small status for the setup page.
  JsonDocument s;
  s["name"] = settings.hostname;
  s["fw"] = FW_VERSION;
  s["wifi"] = doc["wifi"];
  s["ip"] = doc["ip"];
  String out;
  serializeJson(s, out);
  WebServer::setStatus(out);
}

void App::sendSettings(uint32_t client) {
  JsonDocument doc;
  doc["evt"] = "settings";
  settingsToJson(settings, doc["settings"].to<JsonObject>());
  if (client)
    WebServer::send(client, doc);
  else
    WebServer::broadcast(doc);
}

void App::endPreview() {
  textMode.stopPreview(*this);
  _previewClient = 0;
  if (_modeBeforePreview) {
    setMode(_modeBeforePreview, false);
    _modeBeforePreview = nullptr;
  }
  _stateChanged = true;
}

void App::handleMessage(uint32_t client, const char* data, size_t len) {
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, data, len);
  if (e) {
    ack(client, -1, false, "invalid JSON");
    return;
  }
  int id = doc["id"] | -1;
  const char* cmd = doc["cmd"] | "";
  const char* err = nullptr;

  if (strcmp(cmd, "get_state") == 0) {
    ack(client, id, true);
    JsonDocument st;
    fillState(st);
    WebServer::send(client, st);

  } else if (strcmp(cmd, "set_mode") == 0) {
    Mode* m = findMode(doc["mode"] | "");
    if (!m) return ack(client, id, false, "unknown mode");
    if (textMode.previewing()) endPreview();
    setMode(m, persistent(m));
    ack(client, id, true);

  } else if (strcmp(cmd, "set_playlist") == 0) {
    if (!doc["items"].is<JsonArrayConst>()) return ack(client, id, false, "missing items");
    JsonArrayConst arr = doc["items"];
    if (arr.size() > MAX_ITEMS) return ack(client, id, false, "too many items");
    std::vector<Item> items;
    items.reserve(arr.size());
    int i = 0;
    for (JsonObjectConst o : arr) {
      Item it;
      if (!itemFromJson(o, it, err)) {
        static char msg[48];
        snprintf(msg, sizeof(msg), "item %d: %s", i, err);
        return ack(client, id, false, msg);
      }
      items.push_back(it);
      i++;
    }
    textMode.items = std::move(items);
    strlcpy(textMode.playlistName, doc["name"] | "", sizeof(textMode.playlistName));
    markDirty(false, true);
    if (_mode == &textMode && !textMode.previewing()) textMode.restart(*this);
    _stateChanged = true;
    ack(client, id, true);

  } else if (strcmp(cmd, "get_playlist") == 0) {
    JsonDocument out;
    out["evt"] = "playlist";
    out["id"] = id;
    out["name"] = textMode.playlistName;
    JsonArray arr = out["items"].to<JsonArray>();
    for (const Item& it : textMode.items) itemToJson(it, arr.add<JsonObject>());
    WebServer::send(client, out);

  } else if (strcmp(cmd, "preview") == 0) {
    Item it;
    if (!itemFromJson(doc["item"], it, err)) return ack(client, id, false, err);
    if (_mode != &textMode) {
      if (!_modeBeforePreview) _modeBeforePreview = _mode;
      setMode(&textMode, false);
    }
    textMode.startPreview(*this, it);
    _previewClient = client;
    _previewStarted = millis();
    _stateChanged = true;
    ack(client, id, true);

  } else if (strcmp(cmd, "preview_end") == 0) {
    endPreview();
    ack(client, id, true);

  } else if (strcmp(cmd, "get_settings") == 0) {
    ack(client, id, true);
    sendSettings(client);

  } else if (strcmp(cmd, "set_settings") == 0) {
    Settings before = settings;
    JsonObjectConst s = doc["settings"];
    if (s.isNull()) return ack(client, id, false, "missing settings");
    if (!settingsUpdate(settings, s, err)) return ack(client, id, false, err);
    strlcpy(settings.mode, before.mode, sizeof(settings.mode));  // use set_mode for that
    if (strcmp(before.timezone, settings.timezone) != 0) network.applyTimezone(settings.timezone);
    if (strcmp(before.hostname, settings.hostname) != 0) network.applyHostname(settings.hostname);
    network.applyRadio(settings.radio.txQ, settings.radio.sleep);  // no-op when unchanged
    if (strcmp(before.weather.place, settings.weather.place) || before.weather.lat != settings.weather.lat ||
        before.weather.lon != settings.weather.lon || before.weather.fahrenheit != settings.weather.fahrenheit ||
        strcmp(before.weather.country, settings.weather.country) || before.weather.model != settings.weather.model)
      weather.invalidate();
    _appliedBase = 255;  // re-apply brightness now
    markDirty(true, false);
    ack(client, id, true);
    sendSettings(0);
    _stateChanged = true;

  } else if (strcmp(cmd, "set_wifi") == 0) {
    const char* ssid = doc["ssid"] | "";
    const char* pass = doc["password"] | "";
    if (!*ssid || strlen(ssid) > 32 || strlen(pass) > 64) return ack(client, id, false, "invalid ssid or password");
    Storage::saveWifi(ssid, pass);
    ack(client, id, true);
    _rebootAt = millis() + 800;
    _rebootWhy = EventLog::NEW_WIFI;

  } else if (strcmp(cmd, "reboot") == 0) {
    ack(client, id, true);
    _rebootAt = millis() + 500;
    _rebootWhy = EventLog::FROM_APP;

  } else if (strcmp(cmd, "stopwatch") == 0) {
    handleStopwatch(client, id, doc["action"] | "");

  } else if (strcmp(cmd, "timer") == 0) {
    handleTimer(client, id, doc["action"] | "", doc["seconds"]);

  } else {
    ack(client, id, false, "unknown command");
  }
}

// --------------------------------------------------------- stopwatch / timer

void App::handleStopwatch(uint32_t client, int id, const char* action) {
  uint32_t now = millis();
  if (strcmp(action, "start") == 0)
    stopwatchMode.start(now);
  else if (strcmp(action, "pause") == 0)
    stopwatchMode.pause(now);
  else if (strcmp(action, "reset") == 0)
    stopwatchMode.reset();
  else if (strcmp(action, "show") != 0)
    return ack(client, id, false, "action must be start, pause, reset or show");
  if (textMode.previewing()) endPreview();
  setMode(&stopwatchMode, false);
  _stateChanged = true;
  ack(client, id, true);
}

void App::handleTimer(uint32_t client, int id, const char* action, JsonVariantConst seconds) {
  uint32_t now = millis();
  if (strcmp(action, "start") == 0) {
    if (jsonIsNumber(seconds)) {
      long s = jsonNum(seconds, 0);
      if (s <= 0 || s > (long)(TimerMode::MAX_MS / 1000)) return ack(client, id, false, "seconds must be 1-86400");
      timerMode.set((uint32_t)s * 1000);
    } else if (timerMode.done()) {
      timerMode.reset();  // start again with the same length
    }
    timerMode.start(now);
  } else if (strcmp(action, "set") == 0) {
    long s = jsonNum(seconds, 0);
    if (s <= 0 || s > (long)(TimerMode::MAX_MS / 1000)) return ack(client, id, false, "seconds must be 1-86400");
    timerMode.set((uint32_t)s * 1000);
  } else if (strcmp(action, "pause") == 0) {
    timerMode.pause(now);
  } else if (strcmp(action, "reset") == 0) {
    timerMode.reset();
  } else if (strcmp(action, "show") != 0) {
    return ack(client, id, false, "action must be start, set, pause, reset or show");
  }
  if (textMode.previewing()) endPreview();
  setMode(&timerMode, false);
  _stateChanged = true;
  ack(client, id, true);
}
