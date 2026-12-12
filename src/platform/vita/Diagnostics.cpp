#include "platform/vita/Diagnostics.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <string>
#include <vector>
#include <zlib.h>

#include "platform/vita/Storage.h"

namespace twill::dev {
namespace {
constexpr char current[] = "ux0:/data/TwillDev/log.txt";
constexpr char previous[] = "ux0:/data/TwillDev/previous.log";
constexpr char interrupted[] = "ux0:/data/TwillDev/interrupted.log";
std::vector<uint8_t> unrotated;
bool log_failed = false;
constexpr char clean[] = "Dev session closed\n";
constexpr unsigned max_log = 256 * 1024;
constexpr unsigned max_dump = 32 * 1024 * 1024;
using File = std::unique_ptr<FILE, int (*)(FILE*)>;

long length(FILE* f) {
  if (std::fseek(f, 0, SEEK_END)) return -1;
  long size = std::ftell(f);
  return std::fseek(f, 0, SEEK_SET) ? -1 : size;
}

uint32_t word(const unsigned char* p) {
  uint32_t value;
  std::memcpy(&value, p, sizeof value);
  return value;
}

bool dev_process(const unsigned char* data, unsigned size) {
  if (size < 52 || std::memcmp(data, "\x7f" "ELF\1\1\1", 7) ||
      word(data + 16) != 0x00280004 || word(data + 28) != 52 ||
      data[42] != 32 || data[43] != 0) return false;
  const unsigned count = data[44] + 256u * data[45];
  if (count > (size - 52) / 32) return false;
  for (unsigned i = 0; i < count; ++i) {
    auto entry = data + 52 + i * 32;
    if (word(entry) != 4) continue;
    unsigned offset = word(entry + 4), bytes = word(entry + 16);
    if (offset > size || bytes < 54 || bytes > size - offset) continue;
    auto note = data + offset;
    if (word(note + 8) != 0x1002) continue;
    return word(note) == 16 && word(note + 4) == bytes - 28 &&
           !std::memcmp(note + 12, "PROCESS_INFO", 13) &&
           !std::memcmp(note + 44, "TWLD00001", 10);
  }
  return false;
}

bool dev_dump(FILE* file, unsigned size) {
  std::unique_ptr<unsigned char[]> header(new (std::nothrow) unsigned char[65536]);
  z_stream stream{};
  if (!header || inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) return false;
  stream.next_out = header.get();
  stream.avail_out = 65536;
  unsigned char buffer[4096];
  int result = Z_OK;
  for (int i = 0; i < 32 && stream.avail_out && result == Z_OK; ++i) {
    stream.avail_in = std::fread(buffer, 1, sizeof buffer, file);
    if (!stream.avail_in) break;
    stream.next_in = buffer;
    result = inflate(&stream, Z_NO_FLUSH);
  }
  bool ok = (result == Z_STREAM_END || (result == Z_OK && !stream.avail_out)) &&
            dev_process(header.get(), stream.total_out);
  while (ok && result == Z_OK && stream.total_out <= 64 * 1024 * 1024) {
    if (!stream.avail_in) {
      stream.avail_in = std::fread(buffer, 1, sizeof buffer, file);
      if (!stream.avail_in) break;
      stream.next_in = buffer;
    }
    stream.next_out = header.get();
    stream.avail_out = 65536;
    result = inflate(&stream, Z_NO_FLUSH);
  }
  ok = ok && result == Z_STREAM_END && stream.total_in == size && stream.total_out <= 64 * 1024 * 1024;
  inflateEnd(&stream);
  return ok;
}

bool dump_name(const std::string& name) {
  return (name.size() == 50 || name.size() == 53) && name.compare(0, 9, "psp2core-") == 0 &&
         name.find_first_not_of("0123456789", 9) == 19 && name.compare(19, 3, "-0x") == 0 &&
         name.find_first_not_of("0123456789abcdefABCDEF", 22) == 32 &&
         (name.compare(32, std::string::npos, "-eboot.bin.psp2dmp") == 0 ||
          name.compare(32, std::string::npos, "-twill-a.self.psp2dmp") == 0 ||
          name.compare(32, std::string::npos, "-twill-b.self.psp2dmp") == 0);
}
}

bool log_unavailable() { return log_failed; }

FILE* start_log() {
  log_failed = true;
  unrotated.clear();
  File old(std::fopen(current, "rb"), std::fclose);
  if (!old && errno != ENOENT) return nullptr;
  if (old) {
    long size = length(old.get());
    if (size < 0) return nullptr;
    if (size > 0) {
      std::vector<uint8_t> tail(std::min<long>(size, max_log));
      if (std::fseek(old.get(), size - long(tail.size()), SEEK_SET) ||
          std::fread(tail.data(), 1, tail.size(), old.get()) != tail.size()) return nullptr;
      old.reset();
      const bool closed = tail.size() >= sizeof clean - 1 &&
                          !std::memcmp(tail.data() + tail.size() - (sizeof clean - 1), clean, sizeof clean - 1);
      if (!vita::write_saved_file(previous, tail) || (!closed && !vita::write_saved_file(interrupted, tail))) {
        unrotated.swap(tail);
        return nullptr;
      }
    }
  }
  old.reset();
  FILE* log = std::fopen(current, "w");
  log_failed = !log;
  return log;
}

Diagnostics::~Diagnostics() {
  for (auto file : files_)
    if (file) std::fclose(file);
}

void Diagnostics::discover() {
  sizes_[0] = unsigned(unrotated.size());
  for (unsigned i = unrotated.empty() ? 0 : 1; i < 2; ++i) {
    File file(vita::open_saved_file(i ? interrupted : previous), std::fclose);
    if (!file) continue;
    long size = length(file.get());
    if (size <= 0 || size > long(max_log)) continue;
    sizes_[i] = unsigned(size);
    files_[i] = file.release();
  }
  DIR* dir = opendir("ux0:/data");
  if (!dir) return;
  std::string latest;
  while (auto entry = readdir(dir)) {
    std::string name = entry->d_name;
    if (name <= latest || !dump_name(name)) continue;
    File file(std::fopen(("ux0:/data/" + name).c_str(), "rb"), std::fclose);
    if (!file) continue;
    long size = length(file.get());
    if (size <= 0 || size > long(max_dump) || !dev_dump(file.get(), unsigned(size))) continue;
    if (files_[2]) std::fclose(files_[2]);
    files_[2] = file.release();
    sizes_[2] = unsigned(size);
    latest = name;
  }
  closedir(dir);
}

int Diagnostics::read(unsigned file, unsigned offset, unsigned char* output, unsigned capacity, unsigned& total) {
  if (file >= 3 || offset > sizes_[file]) return -1;
  total = sizes_[file];
  unsigned n = std::min(capacity, total - offset);
  if (!n) return 0;
  if (file == 0 && !unrotated.empty()) {
    std::memcpy(output, unrotated.data() + offset, n);
    return int(n);
  }
  auto f = files_[file];
  std::clearerr(f);
  if (std::fseek(f, long(offset), SEEK_SET) || std::fread(output, 1, n, f) != n) return -1;
  return int(n);
}
}
