// Append-only log. Each record is [length u32][crc32 u32][payload], little
// endian. A record cut short by a crash fails its length or checksum and the
// file is truncated back to the last whole record when it is next opened.
#pragma once
#include <cstdint>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace quarry {

inline uint32_t crc32(const void* data, size_t n) {
  static const auto table = [] {
    std::vector<uint32_t> t(256);
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t c = 0xFFFFFFFFu;
  const unsigned char* p = static_cast<const unsigned char*>(data);
  for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

// Little helpers for building and reading record payloads.
struct Writer {
  std::string buf;
  void u8(uint8_t v) { buf.push_back(char(v)); }
  void u32(uint32_t v) { buf.append(reinterpret_cast<const char*>(&v), 4); }
  void str(std::string_view s) { u32(uint32_t(s.size())); buf.append(s); }
  void floats(const float* v, size_t n) { buf.append(reinterpret_cast<const char*>(v), n * sizeof(float)); }
};

struct Reader {
  std::string_view data;
  size_t pos = 0;
  bool ok = true;
  uint8_t u8() { if (pos + 1 > data.size()) { ok = false; return 0; } return uint8_t(data[pos++]); }
  uint32_t u32() { if (pos + 4 > data.size()) { ok = false; return 0; } uint32_t v; std::memcpy(&v, data.data() + pos, 4); pos += 4; return v; }
  std::string_view str() { uint32_t n = u32(); if (!ok || pos + n > data.size()) { ok = false; return {}; } auto s = data.substr(pos, n); pos += n; return s; }
  const char* raw(size_t n) { if (pos + n > data.size()) { ok = false; return nullptr; } const char* p = data.data() + pos; pos += n; return p; }
};

class Wal {
 public:
  static constexpr uint32_t kMaxRecord = 64u << 20;

  Wal() = default;
  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;
  ~Wal() { close(); }

  // Replays every whole record through `onRecord(payload, offsetAfterRecord)`,
  // drops a torn tail, then leaves the log open for appending. Returns the
  // number of bytes dropped.
  uint64_t open(const std::string& path, const std::function<void(std::string_view, uint64_t)>& onRecord) {
    close();
    path_ = path;
    uint64_t good = 0, fileSize = 0;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
      std::string payload;
      for (;;) {
        uint32_t head[2];
        if (std::fread(head, 1, 8, f) != 8) break;
        if (head[0] > kMaxRecord) break;
        payload.resize(head[0]);
        if (head[0] && std::fread(payload.data(), 1, head[0], f) != head[0]) break;
        if (crc32(payload.data(), payload.size()) != head[1]) break;
        good += 8 + uint64_t(head[0]);
        onRecord(payload, good);
      }
      std::fseek(f, 0, SEEK_END);
      fileSize = uint64_t(std::ftell(f));
      std::fclose(f);
    }
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT, 0644);
    if (fd_ < 0) throw std::runtime_error("cannot open log " + path + ": " + std::strerror(errno));
    if (fileSize > good && ::ftruncate(fd_, off_t(good)) != 0)
      throw std::runtime_error("cannot truncate log " + path + ": " + std::strerror(errno));
    ::lseek(fd_, off_t(good), SEEK_SET);
    size_ = good;
    return fileSize > good ? fileSize - good : 0;
  }

  bool isOpen() const { return fd_ >= 0; }
  uint64_t size() const { return size_ + pending_.size(); }

  void append(std::string_view payload) {
    uint32_t head[2] = {uint32_t(payload.size()), crc32(payload.data(), payload.size())};
    pending_.append(reinterpret_cast<const char*>(head), 8);
    pending_.append(payload);
  }

  // Writes buffered records and asks the OS to put them on disk. If that
  // fails (a full disk, say) the buffered records are discarded and the file
  // is cut back to where it was, so the log never holds part of a batch that
  // the caller was told had failed.
  void sync() {
    if (fd_ < 0 || pending_.empty()) return;
    size_t done = 0;
    while (done < pending_.size()) {
      ssize_t n = ::write(fd_, pending_.data() + done, pending_.size() - done);
      if (n < 0) { if (errno == EINTR) continue; rollback("log write failed: "); }
      done += size_t(n);
    }
    if (::fsync(fd_) != 0) rollback("log could not be flushed to disk: ");
    size_ += pending_.size();
    pending_.clear();
  }

  void close() {
    if (fd_ >= 0) { try { sync(); } catch (...) {} ::close(fd_); fd_ = -1; }
    pending_.clear();
  }

  const std::string& path() const { return path_; }

 private:
  [[noreturn]] void rollback(const char* what) {
    const int err = errno;
    pending_.clear();
    if (::ftruncate(fd_, off_t(size_)) == 0) ::lseek(fd_, off_t(size_), SEEK_SET);
    throw std::runtime_error(what + std::string(std::strerror(err)));
  }

  std::string path_;
  int fd_ = -1;
  uint64_t size_ = 0;
  std::string pending_;
};

}  // namespace quarry
