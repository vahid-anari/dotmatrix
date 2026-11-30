// A LittleFS in memory for the host tests: files and folders, a size limit
// counted in 4 KB blocks like the real one, and writes that stop part way when
// the room runs out (as a real full flash does).
#pragma once
#include <Arduino.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#define FILE_READ "r"
#define FILE_WRITE "w"
#define FILE_APPEND "a"

namespace fs {

struct Disk {
  std::map<std::string, std::vector<uint8_t>> files;
  std::map<std::string, bool> dirs;
  size_t blocks = 32;
  size_t blocksUsed() const {
    size_t n = 2 + dirs.size();  // superblock, and a block per folder
    for (auto& f : files) n += f.second.empty() ? 1 : (f.second.size() + 4095) / 4096;
    return n;
  }
};

class File {
 public:
  File() = default;
  File(std::shared_ptr<Disk> d, std::string path, bool dir, bool canWrite)
      : d_(d), path_(path), dir_(dir), write_(canWrite) {
    if (dir) {
      std::string prefix = path == "/" ? "/" : path + "/";
      for (auto& f : d->files)
        if (f.first.compare(0, prefix.size(), prefix) == 0 && f.first.find('/', prefix.size()) == std::string::npos)
          list_.push_back(f.first);
    }
  }
  explicit operator bool() const { return d_ != nullptr; }
  bool isDirectory() { return dir_; }
  const char* name() const {
    size_t s = path_.rfind('/');
    return path_.c_str() + (s == std::string::npos ? 0 : s + 1);
  }
  size_t size() { return dir_ || !d_ ? 0 : data().size(); }
  bool seek(size_t pos) {
    if (!d_ || pos > data().size()) return false;
    pos_ = pos;
    return true;
  }
  size_t read(uint8_t* buf, size_t n) {
    if (!d_ || dir_) return 0;
    auto& v = data();
    size_t take = pos_ >= v.size() ? 0 : std::min(n, v.size() - pos_);
    memcpy(buf, v.data() + pos_, take);
    pos_ += take;
    return take;
  }
  size_t write(const uint8_t* buf, size_t n) {
    if (!d_ || dir_ || !write_) return 0;
    auto& v = data();
    size_t done = 0;
    while (done < n) {
      if (pos_ >= v.size()) {
        v.push_back(buf[done]);
        if (d_->blocksUsed() > d_->blocks) {  // no room for this byte
          v.pop_back();
          break;
        }
      } else {
        v[pos_] = buf[done];
      }
      pos_++;
      done++;
    }
    return done;
  }
  File openNextFile() {
    if (!dir_ || next_ >= list_.size()) return File();
    return File(d_, list_[next_++], false, false);
  }
  void close() { d_.reset(); }
  size_t pos_ = 0;

 private:
  std::vector<uint8_t>& data() { return d_->files[path_]; }
  std::shared_ptr<Disk> d_;
  std::string path_;
  bool dir_ = false, write_ = false;
  std::vector<std::string> list_;
  size_t next_ = 0;
};

class FS {
 public:
  std::shared_ptr<Disk> disk = std::make_shared<Disk>();
  File open(const char* path, const char* mode = FILE_READ) {
    std::string p = path;
    if (disk->dirs.count(p)) return File(disk, p, true, false);
    bool exists = disk->files.count(p) > 0;
    if (mode[0] == 'r' && !exists) return File();
    size_t s = p.rfind('/');
    std::string parent = s == 0 ? "/" : p.substr(0, s);
    if (parent != "/" && !disk->dirs.count(parent)) return File();
    if (mode[0] == 'w') disk->files[p].clear();
    if (mode[0] != 'r' && !exists) {
      disk->files[p];
      if (disk->blocksUsed() > disk->blocks) {
        disk->files.erase(p);
        return File();
      }
    }
    File f(disk, p, false, mode[0] != 'r');
    if (mode[0] == 'a') f.pos_ = disk->files[p].size();
    return f;
  }
  bool exists(const char* path) { return disk->files.count(path) || disk->dirs.count(path); }
  bool remove(const char* path) { return disk->files.erase(path) > 0; }
  bool mkdir(const char* path) {
    if (disk->dirs.count(path)) return true;
    disk->dirs[path] = true;
    return true;
  }
  bool rmdir(const char* path) { return disk->dirs.erase(path) > 0; }
  // (the real one does this through the VFS: truncate("/littlefs/...") )
  void truncate(const char* path, size_t size) {
    auto it = disk->files.find(path);
    if (it != disk->files.end() && it->second.size() > size) it->second.resize(size);
  }
};

// Whether a "log" partition exists, and its size in blocks (the tests set them).
inline bool g_logPartition = true;
inline size_t g_logBlocks = 128;

class LittleFSFS : public FS {
 public:
  bool begin(bool = false, const char* = "/littlefs", uint8_t = 10, const char* label = "spiffs") {
    if (std::string(label) != "log") return true;
    disk->blocks = g_logBlocks;
    return g_logPartition;
  }
  size_t totalBytes() { return disk->blocks * 4096; }
  size_t usedBytes() { return disk->blocksUsed() * 4096; }
};

}  // namespace fs

using fs::File;
extern fs::LittleFSFS LittleFS;
