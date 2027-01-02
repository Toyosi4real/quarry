// Append-only log. Each record is [length u32][crc32 u32][payload], little
// endian. A record cut short by a crash fails its length or checksum and the
// file is truncated back to the last whole record when it is next opened. No
// record is empty: a power cut can leave a stretch of zeros at the end of a
// file, which would read as any number of empty records, checksums included.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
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

// Pass the result of one call as `seed` to the next to checksum data in pieces.
// Eight bytes are taken at a time, each through a table of its own ("slicing
// by eight"): every start reads the whole log through this.
inline uint32_t crc32(const void* data, size_t n, uint32_t seed = 0) {
  static const auto tables = [] {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[0][i] = c;
    }
    for (size_t s = 1; s < 8; ++s)
      for (size_t i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
    return t;
  }();
  uint32_t c = seed ^ 0xFFFFFFFFu;
  const unsigned char* p = static_cast<const unsigned char*>(data);
  for (; n >= 8; n -= 8, p += 8) {
    c ^= uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    c = tables[7][c & 0xFF] ^ tables[6][(c >> 8) & 0xFF] ^ tables[5][(c >> 16) & 0xFF] ^ tables[4][c >> 24] ^
        tables[3][p[4]] ^ tables[2][p[5]] ^ tables[1][p[6]] ^ tables[0][p[7]];
  }
  for (; n > 0; --n, ++p) c = tables[0][(c ^ *p) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

// Size and checksum of the first `limit` bytes of a file (all of it by
// default). Returns false if it cannot be read that far.
inline bool fileChecksum(const std::string& path, uint64_t& bytes, uint32_t& crc, uint64_t limit = UINT64_MAX) {
  bytes = 0; crc = 0;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<char> buf(1u << 20);
  while (bytes < limit) {
    const size_t want = size_t(std::min<uint64_t>(buf.size(), limit - bytes));
    const size_t got = std::fread(buf.data(), 1, want, f);
    if (got == 0) break;
    crc = crc32(buf.data(), got, crc);
    bytes += got;
  }
  const bool ok = !std::ferror(f) && (limit == UINT64_MAX || bytes == limit);
  std::fclose(f);
  return ok;
}

// Asks for what was written to be on the disk itself. On macOS fsync() hands
// the data to the drive and returns while it may still sit in the drive's own
// cache, where a power cut loses it; F_FULLFSYNC waits for the drive. Some file
// systems (network shares, some external disks) refuse that request, and for
// those fsync() is the most there is.
inline bool flushToDisk(int fd) {
#ifdef __APPLE__
  if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
  if (errno == EBADF || errno == EIO) return false;
#endif
  return ::fsync(fd) == 0;
}

// Makes a file created in, renamed into or removed from a folder stay that way
// after a power cut: flushing the file alone does not flush its name. Best
// effort, as some file systems do not support it.
inline void syncDirectory(const std::string& dir) {
  const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  flushToDisk(fd);
  ::close(fd);
}
inline std::string parentOf(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
}

// Flushes a finished file to disk.
inline bool syncFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = flushToDisk(fd);
  ::close(fd);
  return ok;
}

// Writes a small file in full or not at all: after a crash or a power cut
// either the old one is there or the new one, never an empty one. `ownerOnly`
// keeps it from other users of the machine from the moment it exists.
inline void writeFileAtomically(const std::string& path, const std::string& content, bool ownerOnly = false) {
  const std::string tmp = path + ".tmp";
  ::unlink(tmp.c_str());
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, ownerOnly ? 0600 : 0644);
  bool ok = fd >= 0;
  for (size_t done = 0; ok && done < content.size();) {
    const ssize_t n = ::write(fd, content.data() + done, content.size() - done);
    if (n > 0) done += size_t(n);
    else ok = n < 0 && errno == EINTR;
  }
  ok = ok && flushToDisk(fd);
  if (fd >= 0) ok = ::close(fd) == 0 && ok;
  if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) {
    const std::string why = std::strerror(errno);
    ::unlink(tmp.c_str());
    throw std::runtime_error("cannot write " + path + ": " + why);
  }
  syncDirectory(parentOf(path));
}

// Reads parts of a file at any offset, from several threads at once. It goes on
// reading the file it opened even after another has taken its name.
class FileReader {
 public:
  FileReader() = default;
  FileReader(const FileReader&) = delete;
  FileReader& operator=(const FileReader&) = delete;
  ~FileReader() { if (fd_ >= 0) ::close(fd_); }

  void open(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("cannot open " + path + ": " + std::strerror(errno));
    if (fd_ >= 0) ::close(fd_);
    fd_ = fd;
  }
  void swap(FileReader& other) { std::swap(fd_, other.fd_); }

  void read(uint64_t offset, void* to, size_t n, const char* what = "a vector back") const {
    for (size_t done = 0; done < n;) {
      const ssize_t got = ::pread(fd_, static_cast<char*>(to) + done, n - done, off_t(offset + done));
      if (got < 0 && errno == EINTR) continue;
      if (got <= 0) throw std::runtime_error(std::string("cannot read ") + what + " from docs.log: " + (got < 0 ? std::strerror(errno) : "the file is shorter than it was"));
      done += size_t(got);
    }
  }

 private:
  int fd_ = -1;
};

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
  static constexpr uint64_t kHead = 8;   // bytes before each payload

  Wal() = default;
  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;
  ~Wal() { close(); }

  // What reading a log file found: how many whole records, how many bytes
  // they cover, and how long the file is.
  // `error` is the system's reason when the file is there but cannot be read:
  // then nothing is known about what it holds.
  struct Scan { bool exists = false; int error = 0; uint64_t good = 0, fileSize = 0, records = 0; };

  // Reads a log without changing it, passing every whole record to
  // `onRecord(payload, offsetAfterRecord)` and stopping at the first that is
  // cut short or fails its checksum.
  static Scan scan(const std::string& path, const std::function<void(std::string_view, uint64_t)>& onRecord) {
    Scan s;
    errno = 0;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
      s.exists = true;
      std::string payload;
      for (;;) {
        uint32_t head[2];
        if (std::fread(head, 1, 8, f) != 8) break;
        if (head[0] == 0 || head[0] > kMaxRecord) break;
        payload.resize(head[0]);
        if (head[0] && std::fread(payload.data(), 1, head[0], f) != head[0]) break;
        if (crc32(payload.data(), payload.size()) != head[1]) break;
        s.good += 8 + uint64_t(head[0]);
        ++s.records;
        onRecord(payload, s.good);
      }
      if (std::ferror(f)) s.error = errno ? errno : EIO;
      std::fseek(f, 0, SEEK_END);
      s.fileSize = uint64_t(std::ftell(f));
      std::fclose(f);
    } else if (errno != ENOENT) {
      s.exists = true;
      s.error = errno;
    }
    return s;
  }

  // What salvage() read: the whole records it found and the bytes between
  // them that belong to none.
  struct Salvage { uint64_t records = 0, skipped = 0, bytes = 0; };

  // Reads what can be read of a file that a damaged log's end was copied to.
  // Unlike scan() it does not stop at the first record that fails: it moves on
  // a byte at a time until a whole record with a matching checksum begins.
  // The order of the records is kept, but what was lost between them is not
  // known, so this is for looking at, and never replayed onto a live log.
  static Salvage salvage(const std::string& path, const std::function<void(std::string_view)>& onRecord) {
    Salvage s;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) throw std::runtime_error("cannot read " + path + ": " + std::strerror(errno));
    std::string all;
    std::vector<char> buf(1u << 20);
    while (const size_t got = std::fread(buf.data(), 1, buf.size(), f)) all.append(buf.data(), got);
    const bool failed = std::ferror(f);
    std::fclose(f);
    if (failed) throw std::runtime_error("cannot read " + path);
    s.bytes = all.size();
    size_t at = 0;
    while (at + kHead <= all.size()) {
      uint32_t head[2];
      std::memcpy(head, all.data() + at, 8);
      if (head[0] != 0 && head[0] <= kMaxRecord && head[0] <= all.size() - at - kHead &&
          crc32(all.data() + at + kHead, head[0]) == head[1]) {
        onRecord(std::string_view(all.data() + at + kHead, head[0]));
        ++s.records;
        at += kHead + head[0];
      } else {
        ++at;
        ++s.skipped;
      }
    }
    s.skipped += all.size() - at;
    return s;
  }

  // Replays every whole record through `onRecord(payload, offsetAfterRecord)`,
  // drops a torn tail, then leaves the log open for appending. Returns the
  // number of bytes dropped. When whole records follow the one that cannot be
  // read, it was not a write cut short but damage further up, and what is cut
  // off is first copied to a file of its own, setAside().
  uint64_t open(const std::string& path, const std::function<void(std::string_view, uint64_t)>& onRecord) {
    close();
    path_ = path;
    const Scan found = scan(path, onRecord);
    // A disk that fails to read is not a write cut short: cutting the file
    // there would throw away documents that may still be readable later.
    if (found.error) throw std::runtime_error("cannot read log " + path + ": " + std::strerror(found.error));
    const uint64_t good = found.good, fileSize = found.fileSize;
    setAside_.clear();
    if (fileSize > good && recordsFollow(path, good)) {
      setAside_ = path + ".damaged";
      for (int i = 2; ::access(setAside_.c_str(), F_OK) == 0; ++i) setAside_ = path + ".damaged-" + std::to_string(i);
      if (!copyTail(path, good, setAside_)) throw std::runtime_error("log " + path + " is damaged at byte " + std::to_string(good) + " and what follows cannot be copied to " + setAside_);
    }
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT, 0644);
    if (fd_ < 0) throw std::runtime_error("cannot open log " + path + ": " + std::strerror(errno));
    if (!found.exists) syncDirectory(parentOf(path));
    if (fileSize > good && ::ftruncate(fd_, off_t(good)) != 0)
      throw std::runtime_error("cannot truncate log " + path + ": " + std::strerror(errno));
    ::lseek(fd_, off_t(good), SEEK_SET);
    size_ = good;
    return fileSize > good ? fileSize - good : 0;
  }

  bool isOpen() const { return fd_ >= 0; }
  // Bytes on disk. Safe to call while another thread writes.
  uint64_t size() const { return size_.load(std::memory_order_relaxed); }

  void append(std::string_view payload) {
    // Reading stops at a record over the limit as if it were damage, which
    // would lose it and everything after it at the next start.
    if (payload.empty()) throw std::length_error("a log record cannot be empty");
    if (payload.size() > kMaxRecord) throw std::length_error("a log record cannot be larger than 64 MB");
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
    if (!flushToDisk(fd_)) rollback("log could not be flushed to disk: ");
    size_ += pending_.size();
    pending_.clear();
  }

  void close() {
    if (fd_ >= 0) { try { sync(); } catch (...) {} ::close(fd_); fd_ = -1; }
    pending_.clear();
  }

  const std::string& path() const { return path_; }
  // The file was moved along with its folder; the one that is open is still it.
  void moved(const std::string& path) { path_ = path; }
  // Where open() copied the end of a damaged log, or empty.
  const std::string& setAside() const { return setAside_; }

 private:
  // Whether a whole record starts anywhere after the unreadable one at `from`.
  // The bytes of a document rarely look like the length of one that fits in the
  // file, so few checksums are worked out; `budget` bounds them all the same.
  static bool recordsFollow(const std::string& path, uint64_t from) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string tail;
    if (std::fseek(f, long(from), SEEK_SET) == 0) {
      std::vector<char> buf(1u << 20);
      while (const size_t got = std::fread(buf.data(), 1, buf.size(), f)) tail.append(buf.data(), got);
    }
    std::fclose(f);
    uint64_t budget = 1ull << 30;
    for (size_t at = 1; at + 8 < tail.size(); ++at) {
      uint32_t head[2];
      std::memcpy(head, tail.data() + at, 8);
      if (head[0] == 0 || head[0] > kMaxRecord || head[0] > tail.size() - at - 8) continue;
      if (head[0] > budget) return true;   // cannot tell: keep it
      budget -= head[0];
      if (crc32(tail.data() + at + 8, head[0]) == head[1]) return true;
    }
    return false;
  }

  static bool copyTail(const std::string& path, uint64_t from, const std::string& to) {
    FILE* in = std::fopen(path.c_str(), "rb");
    FILE* out = in ? std::fopen(to.c_str(), "wb") : nullptr;
    bool ok = in && out && std::fseek(in, long(from), SEEK_SET) == 0;
    std::vector<char> buf(1u << 20);
    while (ok) {
      const size_t got = std::fread(buf.data(), 1, buf.size(), in);
      if (got == 0) break;
      ok = std::fwrite(buf.data(), 1, got, out) == got;
    }
    ok = ok && !std::ferror(in);
    if (in) std::fclose(in);
    if (out) ok = std::fclose(out) == 0 && ok;
    ok = ok && syncFile(to);
    if (!ok && out) ::unlink(to.c_str());
    return ok;
  }

  [[noreturn]] void rollback(const char* what) {
    const int err = errno;
    pending_.clear();
    // Even when the file cannot be cut, the next write must start where the
    // last whole record ended: after a broken one it would never be read.
    if (::ftruncate(fd_, off_t(size_)) != 0) std::fprintf(stderr, "quarry: cannot cut %s back after a failed write: %s\n", path_.c_str(), std::strerror(errno));
    ::lseek(fd_, off_t(size_), SEEK_SET);
    throw std::runtime_error(what + std::string(std::strerror(err)));
  }

  std::string path_, setAside_;
  int fd_ = -1;
  std::atomic<uint64_t> size_{0};
  std::string pending_;
};

}  // namespace quarry
