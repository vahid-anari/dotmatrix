#pragma once
#include <ArduinoJson.h>

#include "display/Display.h"
#include "model/Settings.h"
#include "modes/ClockMode.h"
#include "modes/Mode.h"
#include "modes/StopwatchMode.h"
#include "modes/TextMode.h"
#include "modes/TimerMode.h"
#include "net/Network.h"
#include "net/Weather.h"
#include "sensors/SensorLog.h"
#include "sensors/Sensors.h"
#include "util/Led.h"

class OffMode : public Mode {
 public:
  const char* id() const override { return "off"; }
  void begin(App& app) override;
  void loop(App&, uint32_t) override {}
  void end(App& app) override;
};

class App {
 public:
  Display display;
  Settings settings;
  Network network;
  Weather weather;
  Sensors sensors;
  TextMode textMode;
  ClockMode clockMode;
  OffMode offMode;
  StopwatchMode stopwatchMode;
  TimerMode timerMode;

  void begin();
  void loop();

  // Brightness for an item (-1 = no override), with night dimming applied.
  uint8_t brightnessFor(int8_t itemBrightness) const;
  bool timeValid() const;
  bool nightActive() const;

 private:
  Led _led{PIN_STATUS_LED, STATUS_LED_INVERTED};
  Mode* _mode = nullptr;
  Mode* _modeBeforePreview = nullptr;
  uint32_t _previewClient = 0;
  uint32_t _previewStarted = 0;

  // One-off scrolling messages (setup instructions, IP address).
  bool _noticeActive = false;
  Item _notice;

  bool _settingsDirty = false;
  bool _playlistDirty = false;
  uint32_t _dirtySince = 0;
  uint32_t _lastState = 0, _lastSensors = 0;
  int8_t _otaShown = -1;
  float _chipC = NAN, _chipMin = NAN, _chipMax = NAN;  // the ESP32's own temperature
  uint32_t _lastChip = 0;  // the upload percentage on the display, -1 none
  uint32_t _lastCleanup = 0;
  uint32_t _lastBrightnessCheck = 0;
  uint8_t _appliedBase = 255;
  uint32_t _rebootAt = 0;
  uint8_t _rebootWhy = 5;       // EventLog::Restart, noted before restarting
  bool _restartLogged = false;
  bool _storageFullLogged = false;
  time_t _lastLogRow = 0;
  float _luxSmooth = -1;      // the light, smoothed over a few seconds (-1 = none yet)
  uint8_t _autoLevel = 255;   // the brightness automatic brightness has reached
  uint8_t _autoWant = 255;    // where it is heading, and since when it wanted that
  uint32_t _autoWantSince = 0, _autoLastStep = 0, _autoLastSample = 0;
  bool _stateChanged = false;
  const char* _resetReason = "";
  bool _otaPendingVerify = false;

  Mode* findMode(const char* id);
  void setMode(Mode* m, bool persist);
  void showNotice(const char* text, bool fast = false);
  void drawOta(int8_t percent);
  void readChip(uint32_t now);
  void updateNotice();
  bool needsSetupNotice() const;
  void markDirty(bool settings, bool playlist);
  void saveIfDue(uint32_t now);
  void checkBrightness(uint32_t now);
  void updateAutoBrightness(uint32_t now);
  bool autoActive() const;  // automatic brightness is on and the light sensor answers
  void updateLed();
  void logSensors();

  // Protocol
  void handleEvents();
  void handleMessage(uint32_t client, const char* data, size_t len);
  void sendHello(uint32_t client);
  void fillState(JsonDocument& doc);
  void broadcastState();
  void fillSensors(JsonObject so);
  void broadcastSensors();
  void sendSettings(uint32_t client);
  void ack(uint32_t client, int id, bool ok, const char* error = nullptr);
  void endPreview();
  void handleStopwatch(uint32_t client, int id, const char* action);
  void handleTimer(uint32_t client, int id, const char* action, JsonVariantConst seconds);
  // Modes that survive a reboot; the stopwatch and timer don't.
  bool persistent(Mode* m) const { return m == &textMode || m == &clockMode || m == &offMode; }

  static void onOnline();
};

extern App app;
