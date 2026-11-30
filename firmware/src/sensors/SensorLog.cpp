#include "SensorLog.h"

#include <LittleFS.h>
#include <math.h>
#include <time.h>
#ifndef HOST_TEST
#include <unistd.h>
#endif

#include <algorithm>
#include <vector>

#include "config.h"

namespace SensorLog {
namespace {

// A series in flash: a folder of files, each holding the rows of one stretch of
// time (a whole number of quarter hours), named by its start in 8 hex digits so
// the names sort by time. Rows are only ever added at a file's end.
struct Series {
  const char* dir;
  uint32_t span;  // seconds one file covers
  uint32_t keep;  // seconds kept
};
const Series MINUTES = {"/m", 6 * 3600, 2 * 86400};     // 360 rows, 6.8 KB a file
const Series QUARTERS = {"/q", 2 * 86400, 30 * 86400};  // 192 rows, 3.6 KB a file

constexpr size_t RESERVE = 6 * 4096;  // kept free for the settings, the events and LittleFS itself
constexpr uint32_t SAVE_EVERY_MS = 10UL * 60 * 1000;
constexpr size_t PENDING_MAX = 120;  // minutes held in RAM while saving fails (two hours)

// Before 0.10.0: one file per series (the minutes rewritten whole; the quarters a ring).
constexpr const char* OLD_MINUTES = "/sensorlog.bin";
constexpr const char* OLD_QUARTERS = "/sensorlog15.bin";
constexpr uint32_t MAGIC1 = 0x534C4F31, MAGIC2 = 0x534C4F32;    // "SLO1" (0.6–0.8), "SLO2" (0.9)
constexpr uint32_t QMAGIC1 = 0x534C5131, QMAGIC2 = 0x534C5132;  // "SLQ1", "SLQ2"
constexpr uint32_t OLD_QUARTER_SLOTS = 30 * 24 * 4;

const char* const MODES[] = {"off", "text", "clock", "stopwatch", "timer", "other"};

fs::LittleFSFS logFs;             // the "log" partition (0.10.0's partition table)
fs::LittleFSFS* store = nullptr;  // where the files are: logFs, or LittleFS with the old table
bool own = false;
bool full = false;  // a save has failed for want of space

Row pending[PENDING_MAX];  // minutes not saved yet, oldest first
size_t nPending = 0;
uint32_t lastTime = 0;  // the newest minute added
uint32_t lastSave = 0;

// The quarter being collected: sums of what the minutes read.
struct Acc {
  uint32_t start = 0;
  float lux = 0;
  int32_t temp = 0, hum = 0, pres = 0, outdoor = 0, chip = 0;
  uint32_t bright = 0;
  uint16_t nLux = 0, nTemp = 0, nHum = 0, nPres = 0, nOut = 0, nOn = 0, nRows = 0, nChip = 0;
  uint8_t mode = 0;
} acc;

// A row as 0.6 to 0.8 wrote it (no chip temperature).
struct __attribute__((packed)) Row1 {
  uint32_t time;
  float lux;
  int16_t temp100;
  uint16_t hum100;
  uint16_t pres10;
  int16_t outdoor10;
  uint8_t brightness;
  uint8_t mode;
};
Row fromRow1(const Row1& o) {
  Row r;
  memcpy(&r, &o, sizeof(Row1));
  r.chipC = INT8_MIN;
  return r;
}

void pathOf(const Series& s, uint32_t start, char* buf, size_t max) {
  snprintf(buf, max, "%s/%08lx", s.dir, (unsigned long)start);
}

// The starts of a series' files in `fs`, oldest first.
std::vector<uint32_t> files(fs::FS& fs, const Series& s) {
  std::vector<uint32_t> out;
  File d = fs.open(s.dir);
  if (!d || !d.isDirectory()) return out;
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    const char* name = f.name();
    const char* slash = strrchr(name, '/');
    if (slash) name = slash + 1;
    char* end;
    unsigned long v = strtoul(name, &end, 16);
    if (end != name && *end == 0 && !f.isDirectory()) out.push_back((uint32_t)v);
    f.close();
  }
  d.close();
  std::sort(out.begin(), out.end());
  return out;
}
std::vector<uint32_t> files(const Series& s) { return store ? files(*store, s) : std::vector<uint32_t>(); }

size_t freeBytes() {
  size_t t = store->totalBytes(), u = store->usedBytes();
  return t > u ? t - u : 0;
}

void removeFile(const Series& s, uint32_t start) {
  char p[24];
  pathOf(s, start, p, sizeof(p));
  store->remove(p);
}

// Back to `size` bytes, after a write that ran out of room part way.
void cutTo(const char* path, size_t size) {
#ifdef HOST_TEST
  store->truncate(path, size);
#else
  char full[48];
  snprintf(full, sizeof(full), "%s%s", own ? "/logfs" : "/littlefs", path);
  truncate(full, size);
#endif
}

// Drops the files that are too old (by the newest row's time) and, while the
// space is short, the oldest file: minutes first (the quarters cover them too);
// never a series' newest file.
void prune(uint32_t newest) {
  for (const Series* s : {&MINUTES, &QUARTERS})
    for (uint32_t start : files(*s))
      if (start + s->span + s->keep <= newest) removeFile(*s, start);
  while (freeBytes() < RESERVE) {
    auto m = files(MINUTES);
    if (m.size() > 1) {
      removeFile(MINUTES, m[0]);
      continue;
    }
    auto q = files(QUARTERS);
    if (q.size() > 1) {
      removeFile(QUARTERS, q[0]);
      continue;
    }
    break;
  }
}

// The time of the last whole row in an open file (0 = none).
uint32_t lastTimeIn(File& f) {
  size_t n = f.size() / sizeof(Row);
  uint32_t t = 0;
  if (n && f.seek((n - 1) * sizeof(Row)) && f.read((uint8_t*)&t, sizeof(t)) == sizeof(t)) return t;
  return 0;
}

// Adds rows (in time order) at the ends of their files. Rows a file already has
// (from a save that failed part way) aren't added again. False if out of room.
bool append(const Series& s, const Row* rows, size_t count) {
  if (!store) return false;
  size_t i = 0;
  while (i < count) {
    uint32_t start = rows[i].time - rows[i].time % s.span;
    size_t j = i;
    while (j < count && rows[j].time - rows[j].time % s.span == start) j++;
    prune(rows[j - 1].time);
    char p[24];
    pathOf(s, start, p, sizeof(p));
    size_t before = 0;
    uint32_t have = 0;
    {
      File f = store->open(p, FILE_READ);
      if (f) {
        before = f.size();
        have = lastTimeIn(f);
        f.close();
      }
    }
    if (before % sizeof(Row)) {  // a torn row from a failed save
      before -= before % sizeof(Row);
      cutTo(p, before);
    }
    while (i < j && rows[i].time <= have) i++;
    if (i < j) {
      size_t want = (j - i) * sizeof(Row);
      File f = store->open(p, FILE_APPEND);
      bool ok = f && f.write((const uint8_t*)&rows[i], want) == want;
      if (f) f.close();
      if (!ok) {
        cutTo(p, before);
        if (!full) LOG("sensorlog: out of room in %s", p);
        full = true;
        return false;
      }
    }
    i = j;
  }
  return true;
}

// The newest row of a series.
bool lastRow(const Series& s, Row& r) {
  auto list = files(s);
  for (auto it = list.rbegin(); it != list.rend(); ++it) {
    char p[24];
    pathOf(s, *it, p, sizeof(p));
    File f = store->open(p, FILE_READ);
    if (!f) continue;
    size_t n = f.size() / sizeof(Row);
    bool ok = n && f.seek((n - 1) * sizeof(Row)) && f.read((uint8_t*)&r, sizeof(Row)) == sizeof(Row);
    f.close();
    if (ok) return true;
  }
  return false;
}

void saveMinutes() {
  if (nPending && append(MINUTES, pending, nPending)) nPending = 0;
}

void flushQuarter() {
  if (!acc.nRows) return;
  Row q;
  q.time = acc.start;
  q.lux = acc.nLux ? acc.lux / acc.nLux : NAN;
  q.temp100 = acc.nTemp ? (int16_t)(acc.temp / acc.nTemp) : INT16_MIN;
  q.hum100 = acc.nHum ? (uint16_t)(acc.hum / acc.nHum) : 0xFFFF;
  q.pres10 = acc.nPres ? (uint16_t)(acc.pres / acc.nPres) : 0xFFFF;
  q.outdoor10 = acc.nOut ? (int16_t)(acc.outdoor / acc.nOut) : INT16_MIN;
  q.brightness = acc.nOn * 2 >= acc.nRows ? (uint8_t)lroundf((float)acc.bright / acc.nOn) : 0xFF;
  q.mode = acc.mode;
  q.chipC = acc.nChip ? (int8_t)lroundf((float)acc.chip / acc.nChip) : INT8_MIN;
  append(QUARTERS, &q, 1);
  acc = Acc();
}

void collect(const Row& r) {
  uint32_t start = r.time - r.time % QUARTER_S;
  if (acc.nRows && start != acc.start) flushQuarter();
  acc.start = start;
  acc.nRows++;
  if (!isnan(r.lux)) acc.lux += r.lux, acc.nLux++;
  if (r.temp100 != INT16_MIN) acc.temp += r.temp100, acc.nTemp++;
  if (r.hum100 != 0xFFFF) acc.hum += r.hum100, acc.nHum++;
  if (r.pres10 != 0xFFFF) acc.pres += r.pres10, acc.nPres++;
  if (r.outdoor10 != INT16_MIN) acc.outdoor += r.outdoor10, acc.nOut++;
  if (r.brightness != 0xFF) acc.bright += r.brightness, acc.nOn++;
  if (r.chipC != INT8_MIN) acc.chip += r.chipC, acc.nChip++;
  acc.mode = r.mode;
}

// --------------------------------------------------------------- older files

// Lets the idle task run during the long copies at the start (its watchdog).
void breathe() {
#ifndef HOST_TEST
  delay(1);
#endif
}

// Files left in the main file system (0.10.0 run with the old partition table,
// then flashed over USB with the new one) move to the log partition.
void moveFromMain() {
  std::vector<uint8_t> buf;
  for (const Series* s : {&MINUTES, &QUARTERS}) {
    for (uint32_t start : files(LittleFS, *s)) {
      char p[24];
      pathOf(*s, start, p, sizeof(p));
      File in = LittleFS.open(p, FILE_READ);
      if (in) {
        buf.resize(in.size());
        size_t got = in.read(buf.data(), buf.size());
        in.close();
        got -= got % sizeof(Row);
        if (got) append(*s, (const Row*)buf.data(), got / sizeof(Row));
      }
      breathe();
      LittleFS.remove(p);
    }
    LittleFS.rmdir(s->dir);
  }
}

// The single files from before 0.10.0, copied into the new ones and removed.
void convertOld() {
  // The minutes: read into memory first (they're the larger file), so with the
  // old partition table their room is free before the quarters are copied.
  std::vector<Row> minutes;
  File f = LittleFS.open(OLD_MINUTES, FILE_READ);
  if (f) {
    uint32_t hdr[2];
    if (f.read((uint8_t*)hdr, sizeof(hdr)) == sizeof(hdr) && (hdr[0] == MAGIC1 || hdr[0] == MAGIC2) &&
        hdr[1] <= 48 * 60) {
      minutes.reserve(hdr[1]);
      for (uint32_t i = 0; i < hdr[1]; i++) {
        Row r;
        if (hdr[0] == MAGIC2) {
          if (f.read((uint8_t*)&r, sizeof(Row)) != sizeof(Row)) break;
        } else {
          Row1 r1;
          if (f.read((uint8_t*)&r1, sizeof(Row1)) != sizeof(Row1)) break;
          r = fromRow1(r1);
        }
        if (minutes.empty() || r.time > minutes.back().time) minutes.push_back(r);
      }
    }
    f.close();
    LittleFS.remove(OLD_MINUTES);
  }

  f = LittleFS.open(OLD_QUARTERS, FILE_READ);
  if (f) {
    uint32_t hdr[3];
    if (f.read((uint8_t*)hdr, sizeof(hdr)) == sizeof(hdr) && (hdr[0] == QMAGIC1 || hdr[0] == QMAGIC2)) {
      bool v1 = hdr[0] == QMAGIC1;
      size_t size = v1 ? sizeof(Row1) : sizeof(Row);
      uint32_t head = hdr[1] % OLD_QUARTER_SLOTS, count = min<uint32_t>(hdr[2], OLD_QUARTER_SLOTS);
      Row batch[32];
      size_t nb = 0;
      uint32_t last = 0;
      for (uint32_t i = 0; i < count; i++) {
        uint32_t slot = (head + OLD_QUARTER_SLOTS - count + i) % OLD_QUARTER_SLOTS;
        Row r;
        if (!f.seek(sizeof(hdr) + slot * size)) break;
        if (v1) {
          Row1 r1;
          if (f.read((uint8_t*)&r1, sizeof(Row1)) != sizeof(Row1)) break;
          r = fromRow1(r1);
        } else if (f.read((uint8_t*)&r, sizeof(Row)) != sizeof(Row)) {
          break;
        }
        if (r.time <= last) continue;
        last = r.time;
        batch[nb++] = r;
        if (nb == 32 || i + 1 == count) {
          append(QUARTERS, batch, nb);
          nb = 0;
          breathe();
        }
      }
      if (nb) append(QUARTERS, batch, nb);
      LOG("sensorlog: %u quarter hours copied", (unsigned)count);
    }
    f.close();
    LittleFS.remove(OLD_QUARTERS);
  }
  LittleFS.remove("/sensorlog15.tmp");  // 0.9.0's conversion, cut short
  LittleFS.remove("/sensorlog.tmp");    // 0.6

  if (!minutes.empty()) {
    append(MINUTES, minutes.data(), minutes.size());
    LOG("sensorlog: %u minutes copied", (unsigned)minutes.size());
  }
}

// One CSV line for `r` (or the header when r is null) into buf; returns its length.
size_t formatLine(const Row* r, bool human, char* buf, size_t max) {
  if (!r)
    return snprintf(buf, max, human ? "time,lux,temp_c,humidity,pressure_hpa,outdoor_c,brightness,mode,chip_c\n"
                                    : "t,lux,temp_c,humidity,pressure_hpa,outdoor_c,brightness,mode,chip_c\n");
  char ts[20], lx[12] = "", tc[10] = "", hu[8] = "", pr[10] = "", od[8] = "", br[4] = "", ch[6] = "";
  if (human) {
    time_t t = r->time;
    struct tm lt;
    localtime_r(&t, &lt);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", &lt);
  } else {
    snprintf(ts, sizeof(ts), "%lu", (unsigned long)r->time);
  }
  if (!isnan(r->lux)) snprintf(lx, sizeof(lx), r->lux < 10 ? "%.2f" : "%.1f", r->lux);
  if (r->temp100 != INT16_MIN) snprintf(tc, sizeof(tc), "%.2f", r->temp100 / 100.0);
  if (r->hum100 != 0xFFFF) snprintf(hu, sizeof(hu), "%.1f", r->hum100 / 100.0);
  if (r->pres10 != 0xFFFF) snprintf(pr, sizeof(pr), "%.1f", 500 + r->pres10 / 10.0);
  if (r->outdoor10 != INT16_MIN) snprintf(od, sizeof(od), "%.1f", r->outdoor10 / 10.0);
  if (r->brightness != 0xFF) snprintf(br, sizeof(br), "%u", r->brightness);
  if (r->chipC != INT8_MIN) snprintf(ch, sizeof(ch), "%d", r->chipC);
  return snprintf(buf, max, "%s,%s,%s,%s,%s,%s,%s,%s,%s\n", ts, lx, tc, hu, pr, od, br,
                  MODES[r->mode < 6 ? r->mode : 5], ch);
}

}  // namespace

void begin() {
  if (logFs.begin(true, "/logfs", 4, "log")) {
    store = &logFs;
    own = true;
  } else {
    store = &LittleFS;  // the old partition table: share the main file system
  }
  store->mkdir(MINUTES.dir);
  store->mkdir(QUARTERS.dir);
  if (own) moveFromMain();
  convertOld();
  LOG("sensorlog: %s, %u of %u KB used", own ? "own partition" : "shared", (unsigned)(bytesUsed() / 1024),
      (unsigned)(bytesTotal() / 1024));

  // Pick up where it stopped: the newest minute, and the quarter it was in.
  Row last;
  if (!lastRow(MINUTES, last)) return;
  lastTime = last.time;
  uint32_t start = last.time - last.time % QUARTER_S;
  Row q;
  if (lastRow(QUARTERS, q) && q.time >= start) return;  // that quarter was saved
  char p[24];
  pathOf(MINUTES, last.time - last.time % MINUTES.span, p, sizeof(p));  // a quarter is never split across files
  File f = store->open(p, FILE_READ);
  if (!f) return;
  Row r;
  while (f.read((uint8_t*)&r, sizeof(Row)) == sizeof(Row))
    if (r.time >= start) collect(r);
  f.close();
}

void add(const Row& r) {
  if (r.time <= lastTime) return;  // the clock went back: keep the files in time order
  lastTime = r.time;
  if (nPending == PENDING_MAX) {
    memmove(pending, pending + 1, (PENDING_MAX - 1) * sizeof(Row));
    nPending--;
  }
  pending[nPending++] = r;
  collect(r);
}

void loop(uint32_t now) {
  if (nPending && now - lastSave >= SAVE_EVERY_MS) {
    lastSave = now;
    saveMinutes();
  }
}

void flush() { saveMinutes(); }

bool storageFull() { return full; }
size_t bytesUsed() { return store ? store->usedBytes() : 0; }
size_t bytesTotal() { return store ? store->totalBytes() : 0; }
bool ownPartition() { return own; }

std::shared_ptr<Cursor> csv(bool quarters, bool human, uint32_t since) {
  auto c = std::make_shared<Cursor>();
  c->quarters = quarters;
  c->human = human;
  c->since = since;
  return c;
}

// Rows are read from the files as they're sent, 20 at a time, then the minutes
// not saved yet. The first file read is found from the names, and the first row
// in it by halving (rows are in time order), so asking for what's new is quick.
void Cursor::readAhead() {
  have = used = 0;
  const Series& s = quarters ? QUARTERS : MINUTES;
  while (!inMemory && !have) {
    if (!file) {  // the first file that can hold a row after `since`
      auto list = files(s);
      auto it = std::find_if(list.begin(), list.end(), [&](uint32_t st) { return st + s.span > since; });
      if (it == list.end()) {
        inMemory = true;
        break;
      }
      file = *it;
      index = 0;
      if (since > file) {  // by halving
        char p[24];
        pathOf(s, file, p, sizeof(p));
        File f = store->open(p, FILE_READ);
        if (f) {
          uint32_t lo = 0, hi = f.size() / sizeof(Row);
          while (lo < hi) {
            uint32_t mid = (lo + hi) / 2, t = 0;
            bool ok = f.seek(mid * sizeof(Row)) && f.read((uint8_t*)&t, sizeof(t)) == sizeof(t);
            if (ok && t <= since)
              lo = mid + 1;
            else
              hi = mid;
          }
          index = lo;
          f.close();
        }
      }
    }
    char p[24];
    pathOf(s, file, p, sizeof(p));
    File f = store->open(p, FILE_READ);
    if (f) {
      size_t total = f.size() / sizeof(Row);
      if (index < total && f.seek(index * sizeof(Row))) {
        size_t want = min<size_t>(total - index, sizeof(rows) / sizeof(Row));
        have = f.read((uint8_t*)rows, want * sizeof(Row)) / sizeof(Row);
        index += have;
      }
      f.close();
    }
    if (!have) {  // this file is done (or gone): the next one
      auto list = files(s);
      auto it = std::upper_bound(list.begin(), list.end(), file);
      if (it == list.end()) {
        inMemory = true;
        break;
      }
      file = *it;
      index = 0;
    }
  }
}

bool Cursor::nextRow(Row& r) {
  for (;;) {
    if (used < have) {
      r = rows[used++];
    } else if (!inMemory) {
      readAhead();
      continue;
    } else if (!quarters && memIndex < nPending) {
      r = pending[memIndex++];
    } else {
      return false;
    }
    if (r.time > since && r.time > lastSent) {
      lastSent = r.time;
      return true;
    }
  }
}

size_t Cursor::next(uint8_t* buf, size_t max) {
  constexpr int ROWS_A_CALL = 20;
  size_t out = 0;
  int made = 0;
  while (out < max) {
    if (sent >= len) {  // make the next line
      if (!headerDone) {
        len = formatLine(nullptr, human, text, sizeof(text));
        headerDone = true;
      } else {
        if (made >= ROWS_A_CALL) break;  // the rest at the next call
        Row r;
        if (!nextRow(r)) break;
        len = formatLine(&r, human, text, sizeof(text));
        made++;
      }
      sent = 0;
    }
    size_t take = min(len - sent, max - out);
    memcpy(buf + out, text + sent, take);
    out += take;
    sent += take;
  }
  return out;
}

#ifdef HOST_TEST
fs::LittleFSFS* testStore() { return store; }
void testReset(bool keepFlash) {  // keepFlash: a restart; else a new board
  if (!keepFlash) logFs.disk = std::make_shared<fs::Disk>();
  store = nullptr;
  own = full = false;
  nPending = 0;
  lastTime = lastSave = 0;
  acc = Acc();
}
#endif

const char* const* modeNames() { return MODES; }

uint8_t modeIndex(const char* id) {
  for (uint8_t i = 0; i < 5; i++)
    if (strcmp(MODES[i], id) == 0) return i;
  return 5;
}

}  // namespace SensorLog
