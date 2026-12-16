#pragma once
#include "params.h"
#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using twill::perf_case::kSeed;

[[noreturn]] void fail(const char* format, ...) {
  std::fprintf(stderr, "twill_perf: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fprintf(stderr, "\n");
  std::exit(1);
}

[[noreturn]] void infra(const char* format, ...) {
  std::fprintf(stderr, "twill_perf infrastructure: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fprintf(stderr, "\n");
  std::exit(2);
}

uint64_t fnv1a(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

std::string hex64(uint64_t value) {
  char text[17];
  std::snprintf(text, sizeof text, "%016" PRIx64, value);
  return text;
}

std::string hex_digest(const void* data, size_t size) { return "fnv1a64:" + hex64(fnv1a(1469598103934665603ull, data, size)); }

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return false;
  out.clear();
  uint8_t buffer[65536];
  size_t got;
  while ((got = std::fread(buffer, 1, sizeof buffer, file)) > 0) out.insert(out.end(), buffer, buffer + got);
  const bool ok = std::ferror(file) == 0;
  std::fclose(file);
  return ok;
}

std::string read_text(const std::string& path, bool& ok) {
  std::vector<uint8_t> bytes;
  ok = read_file(path, bytes);
  return std::string(bytes.begin(), bytes.end());
}

struct Output {
  FILE* file = nullptr;
  uint64_t bytes = 0;

  explicit Output(const std::string& path) : file(std::fopen(path.c_str(), "wb")) {
    if (!file) infra("cannot write %s: %s", path.c_str(), std::strerror(errno));
  }
  ~Output() {
    if (file) std::fclose(file);
  }
  Output(const Output&) = delete;
  Output& operator=(const Output&) = delete;

  void write(const void* data, size_t size) {
    if (size && std::fwrite(data, 1, size, file) != size) infra("short write: %s", std::strerror(errno));
    bytes += size;
  }
  void text(const std::string& value) { write(value.data(), value.size()); }
  void u32(uint32_t value) { write(&value, sizeof value); }
  void close() {
    if (!file) return;
    const bool ok = std::fclose(file) == 0;
    file = nullptr;
    if (!ok) infra("short write: %s", std::strerror(errno));
  }
};

struct Unit {
  std::string name;
  std::string unit;
};

struct Count {
  std::string name;
  uint64_t value;
};

struct Input {
  const char* name;
  std::string digest;
};

void print_measurement(const char* name, const std::vector<Unit>& units, const std::vector<Count>& counts,
                       const std::vector<Input>& inputs, uint64_t output_bytes) {
  std::printf("{\"case\":\"%s\",\"seed\":%d,\"units\":{", name, kSeed);
  for (size_t i = 0; i < units.size(); ++i)
    std::printf("%s\"%s\":\"%s\"", i ? "," : "", units[i].name.c_str(), units[i].unit.c_str());
  std::printf("},\"counters\":{");
  for (size_t i = 0; i < counts.size(); ++i)
    std::printf("%s\"%s\":%" PRIu64, i ? "," : "", counts[i].name.c_str(), counts[i].value);
  std::printf("},\"inputs\":{");
  for (size_t i = 0; i < inputs.size(); ++i)
    std::printf("%s\"%s\":\"%s\"", i ? "," : "", inputs[i].name, inputs[i].digest.c_str());
  std::printf("},\"output_bytes\":%" PRIu64 "}\n", output_bytes);
}

}
