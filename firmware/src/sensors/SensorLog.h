#pragma once
#include <Arduino.h>

#include <memory>

// A record of the sensors, in two series:
//   - minutes: a row a minute for the last two days;
//   - quarters: 15-minute averages for the last 30 days.
// Each row has what the sensors read, what the display was doing (it warms
// the case) and the weather outside, to compare. Served as CSV: /log.csv (the
// minutes, for people) and /api/log (either series, for the app).
//
// Since 0.10.0 both live in flash as small files, one per stretch of time, that
// only ever grow at the end; the oldest file goes when it's too old or the space
// runs short. (Before, the minutes were one 55 KB file rewritten whole every ten
// minutes, which needs twice its size free: in the 128 KB file system both
// series quietly stopped being saved after about two weeks.) The files go in
// their own "log" partition when the display has been flashed over USB with
// 0.10.0's partition table; with the old table they share the 128 KB with the
// settings and keep what fits.
namespace SensorLog {

struct __attribute__((packed)) Row {
  uint32_t time;      // Unix time (UTC) of the minute, or of the quarter's start
  float lux;          // NAN = no reading
  int16_t temp100;    // 1/100 °C; INT16_MIN = no reading
  uint16_t hum100;    // 1/100 %; 0xFFFF = no reading
  uint16_t pres10;    // 1/10 hPa above 500 hPa; 0xFFFF = no reading
  int16_t outdoor10;  // 1/10 °C outside; INT16_MIN = none
  uint8_t brightness; // 0..15 as shown (a quarter: the average); 0xFF = display off
  uint8_t mode;       // index into modeNames()
  int8_t chipC;       // the ESP32's own temperature, whole °C; INT8_MIN = none (since 0.9.0)
};

constexpr uint32_t EVERY_S = 60;
constexpr uint32_t QUARTER_S = 15 * 60;

void begin();               // mount the log's storage, convert older files, pick up where it stopped
void add(const Row& r);     // a minute's row; also feeds the quarters
void loop(uint32_t now);    // saves the minutes every ten minutes
void flush();               // saves the minutes now (before a restart)
bool storageFull();         // a save failed for want of room (since the start)

// The log's own storage: bytes used and in all, and whether it has its own partition.
size_t bytesUsed();
size_t bytesTotal();
bool ownPartition();

// CSV, made in pieces for a chunked HTTP response: each download gets its own
// Cursor; next() fills up to `max` bytes and returns how many (0 at the end).
struct Cursor {
  bool quarters = false;  // which series
  bool human = false;     // local time "2026-11-12 18:05" (else Unix time "t")
  uint32_t since = 0;     // only rows after this time
  bool headerDone = false;
  uint32_t file = 0;      // the start of the file being read (0 = not found yet)
  uint32_t index = 0;     // the next row in it
  bool inMemory = false;  // past the files: the minutes not saved yet
  size_t memIndex = 0;
  uint32_t lastSent = 0;  // never a row twice, even if the minutes are saved meanwhile
  Row rows[20];           // rows read ahead, a few at a time
  uint8_t have = 0, used = 0;
  char text[128];         // the line being sent, and how much of it is out
  size_t len = 0, sent = 0;
  // Fills buf with the next lines, a few rows a call (0.9.1) so the main loop
  // gets its turn between pieces and the clock keeps moving. 0 = the end.
  size_t next(uint8_t* buf, size_t max);

 private:
  bool nextRow(Row& r);
  void readAhead();
};
std::shared_ptr<Cursor> csv(bool quarters, bool human, uint32_t since);

const char* const* modeNames();
uint8_t modeIndex(const char* id);

}  // namespace SensorLog
