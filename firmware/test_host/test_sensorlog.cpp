// Host tests for the sensor log's files (0.10.0): days of rows into a LittleFS
// in memory, with its own partition or sharing the old 128 KB, restarts, the
// files from before 0.10.0, and the CSV the app fetches.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <LittleFS.h>

#include "../src/sensors/SensorLog.h"

uint32_t g_fakeMillis = 0;
FakeSerial Serial;
fs::LittleFSFS LittleFS;

namespace SensorLog {
fs::LittleFSFS* testStore();
void testReset(bool keepFlash);
}  // namespace SensorLog

static int failures = 0;
#define CHECK(cond)                                                  \
  do {                                                               \
    if (!(cond)) {                                                   \
      std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                    \
    }                                                                \
  } while (0)

static const uint32_t T0 = 1763000000 - 1763000000 % 86400;  // a midnight (UTC) in Nov 2025

static SensorLog::Row row(uint32_t t) {
  SensorLog::Row r;
  r.time = t;
  r.lux = 10;
  r.temp100 = 2200 + (t / 60) % 100;
  r.hum100 = 4000;
  r.pres10 = 5000;
  r.outdoor10 = 50;
  r.brightness = 3;
  r.mode = 2;
  r.chipC = 60;
  return r;
}

// Runs the display from `from` to `to` (Unix time), a row a minute.
static void run(uint32_t from, uint32_t to) {
  for (uint32_t t = from; t < to; t += 60) {
    g_fakeMillis += 60000;
    SensorLog::add(row(t));
    SensorLog::loop(g_fakeMillis);
  }
}

// The times in a CSV download.
static std::vector<uint32_t> fetch(bool quarters, uint32_t since) {
  auto c = SensorLog::csv(quarters, false, since);
  std::string text;
  uint8_t buf[700];
  for (size_t n; (n = c->next(buf, sizeof(buf))) > 0;) text.append((const char*)buf, n);
  std::vector<uint32_t> out;
  size_t pos = text.find('\n') + 1;  // past the header
  while (pos < text.size()) {
    out.push_back((uint32_t)strtoul(text.c_str() + pos, nullptr, 10));
    pos = text.find('\n', pos) + 1;
  }
  return out;
}

static bool increasing(const std::vector<uint32_t>& v) {
  for (size_t i = 1; i < v.size(); i++)
    if (v[i] <= v[i - 1]) return false;
  return true;
}

// A restart: memory gone, the flash kept.
static void reboot() {
  SensorLog::testReset(true);
  SensorLog::begin();
}

static void fresh(bool partition, size_t mainBlocks = 32) {
  fs::g_logPartition = partition;
  SensorLog::testReset(false);
  LittleFS.disk = std::make_shared<fs::Disk>();
  LittleFS.disk->blocks = mainBlocks;
  // what else lives in the main file system
  LittleFS.open("/settings.json", "w").write((const uint8_t*)std::string(1500, 'x').data(), 1500);
  LittleFS.open("/playlist.json", "w").write((const uint8_t*)std::string(800, 'x').data(), 800);
  LittleFS.open("/events2.bin", "w").write((const uint8_t*)std::string(1300, 'x').data(), 1300);
}

static void testOwnPartition() {
  std::puts("own partition");
  fresh(true);
  SensorLog::begin();
  CHECK(SensorLog::ownPartition());
  run(T0, T0 + 40 * 86400);  // 40 days
  CHECK(!SensorLog::storageFull());
  auto q = fetch(true, 0);
  CHECK(increasing(q));
  CHECK(!q.empty() && q.back() == T0 + 40 * 86400 - 2 * 900);  // the last whole quarter
  CHECK(!q.empty() && q.front() >= T0 + 10 * 86400 - 2 * 86400 && q.front() <= T0 + 10 * 86400);  // 30 days (+ a file)
  auto m = fetch(false, 0);
  CHECK(increasing(m));
  CHECK(!m.empty() && m.back() == T0 + 40 * 86400 - 60);  // up to the last minute (the unsaved ones from memory)
  CHECK(!m.empty() && m.front() <= T0 + 38 * 86400 && m.front() >= T0 + 38 * 86400 - 6 * 3600);
  // asking for what's new
  uint32_t since = T0 + 40 * 86400 - 3600 - 30;
  auto recent = fetch(false, since);
  CHECK(recent.size() == 60 && recent.front() == since + 30);
  auto rq = fetch(true, T0 + 39 * 86400);
  CHECK(!rq.empty() && rq.front() == T0 + 39 * 86400 + 900);
  CHECK(SensorLog::bytesUsed() < SensorLog::bytesTotal() / 2);
}

static void testReboot() {
  std::puts("reboot");
  fresh(true);
  SensorLog::begin();
  uint32_t end = T0 + 86400 + 7 * 60;  // 7 minutes into a quarter hour
  run(T0, end);
  SensorLog::flush();  // as before a restart from the app or an update
  reboot();
  run(end, end + 3600);
  auto m = fetch(false, 0);
  CHECK(increasing(m) && m.size() == (86400 + 7 * 60 + 3600) / 60);  // nothing lost, nothing twice
  auto q = fetch(true, 0);
  CHECK(increasing(q) && q.size() == (86400 + 7 * 60 + 3600) / 900);
  // a power cut: up to ten minutes go, the quarters still don't repeat
  uint32_t t = end + 3600;
  run(t, t + 25 * 60);
  reboot();
  run(t + 25 * 60, t + 3600);
  CHECK(increasing(fetch(false, 0)));
  q = fetch(true, 0);
  uint32_t last = t + 3600 - 60;
  CHECK(increasing(q) && q.back() == last - last % 900 - 900);  // the last whole quarter
}

static void testShared() {
  std::puts("old partition table (shared 128 KB)");
  fresh(false);
  SensorLog::begin();
  CHECK(!SensorLog::ownPartition());
  run(T0, T0 + 40 * 86400);
  auto q = fetch(true, 0);
  CHECK(increasing(q) && !q.empty() && q.back() == T0 + 40 * 86400 - 2 * 900);
  CHECK(!q.empty() && q.front() <= T0 + 40 * 86400 - 20 * 86400);  // weeks of quarters fit
  auto m = fetch(false, 0);
  CHECK(increasing(m) && !m.empty() && m.back() == T0 + 40 * 86400 - 60);
  // the settings can still be saved
  CHECK(LittleFS.disk->blocks - LittleFS.disk->blocksUsed() >= 4);
  auto f = LittleFS.open("/settings.tmp", "w");
  CHECK(f.write((const uint8_t*)std::string(1500, 'y').data(), 1500) == 1500);
}

static void testFull() {
  std::puts("full flash");
  fresh(false, 10);  // far too small: saves fail, nothing breaks
  SensorLog::begin();
  run(T0, T0 + 3 * 86400);
  auto m = fetch(false, 0);
  CHECK(increasing(m) && !m.empty() && m.back() == T0 + 3 * 86400 - 60);
  CHECK(increasing(fetch(true, 0)));
  CHECK(SensorLog::storageFull());
  for (auto& f : LittleFS.disk->files)
    if (f.first[1] == 'm' || f.first[1] == 'q') CHECK(f.second.size() % sizeof(SensorLog::Row) == 0);
}

// The files from before 0.10.0: SLO2 minutes, SLQ1 quarters in a ring that has wrapped.
static void testConvert() {
  std::puts("convert 0.9 files");
  fresh(true);
  LittleFS.disk->blocks = 40;
  {
    auto f = LittleFS.open("/sensorlog.bin", "w");
    uint32_t hdr[2] = {0x534C4F32, 100};
    f.write((const uint8_t*)hdr, sizeof(hdr));
    for (uint32_t i = 0; i < 100; i++) {
      auto r = row(T0 + 10 * 86400 + i * 60);
      f.write((const uint8_t*)&r, sizeof(r));
    }
  }
  {
    auto f = LittleFS.open("/sensorlog15.bin", "w");
    const uint32_t slots = 2880, head = 5;
    uint32_t hdr[3] = {0x534C5131, head, slots};
    f.write((const uint8_t*)hdr, sizeof(hdr));
    for (uint32_t s = 0; s < slots; s++) {
      uint32_t age = (head + slots - 1 - s) % slots;  // slot head-1 is the newest
      auto r = row(T0 + 10 * 86400 - 900 - age * 900);
      f.write((const uint8_t*)&r, 18);  // without the chip temperature
    }
  }
  SensorLog::begin();
  CHECK(!LittleFS.exists("/sensorlog.bin") && !LittleFS.exists("/sensorlog15.bin"));
  auto q = fetch(true, 0);
  CHECK(q.size() >= 2880 - 192 && increasing(q) && q.back() == T0 + 10 * 86400 - 900);
  auto m = fetch(false, 0);
  CHECK(m.size() == 100 && m.front() == T0 + 10 * 86400);
  run(T0 + 10 * 86400 + 100 * 60, T0 + 10 * 86400 + 200 * 60);  // carries on after them
  CHECK(fetch(false, 0).size() == 200 && increasing(fetch(true, 0)));
}

// 0.10.0 first ran with the old table, then was flashed over USB with the new one.
static void testMove() {
  std::puts("move to the log partition");
  fresh(false);
  SensorLog::begin();
  run(T0, T0 + 5 * 86400);
  auto q = fetch(true, 0), m = fetch(false, 0);
  SensorLog::flush();
  fs::g_logPartition = true;
  SensorLog::testReset(false);
  SensorLog::begin();
  CHECK(SensorLog::ownPartition() && !LittleFS.exists("/m") && !LittleFS.exists("/q"));
  CHECK(fetch(true, 0) == q && fetch(false, 0) == m);
}

int main() {
  testOwnPartition();
  testReboot();
  testShared();
  testFull();
  testConvert();
  testMove();
  std::printf("%s (%d failure%s)\n", failures ? "FAILED" : "ok", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
