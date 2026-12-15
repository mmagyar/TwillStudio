#pragma once
#include <cstddef>
#include <cstdint>

#if defined(__GNUC__)
#define TWILL_PLUCK_INLINE __attribute__((always_inline)) inline
#else
#define TWILL_PLUCK_INLINE inline
#endif

namespace twill::perf_case {

constexpr size_t kPluckHeaderBytes = 16;
constexpr size_t kPluckSpanBytes = 96;
constexpr size_t kPluckMaxSpans = 6144;
constexpr size_t kPluckMaxFrames = 2700000;

struct PluckSpan {
  int job = 0;
  uint32_t clock = 0;
  int n = 12;
  int size = 0;
  int32_t gate = 0;
  int quiet = 0;
  uint32_t started = 0;
  float note = 60;
  float harmonics = 0.5f;
  float timbre = 0.5f;
  float morph = 0.5f;
  float decay = 0.5f;
  float lpg_colour = 0.5f;
  float fm_amount = 0;
  float timbre_amount = 0;
  float morph_amount = 0;
  bool use_lpg = true;
  int engine = 19;
  float arp_step = 0;
  float level = 1;
  float envelope = 1;
  float gl = 0.5f;
  float gr = 0.5f;
  uint32_t section = 0;
};

TWILL_PLUCK_INLINE uint32_t pluck_u32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

TWILL_PLUCK_INLINE int32_t pluck_i32(const uint8_t* p) { return static_cast<int32_t>(pluck_u32(p)); }

TWILL_PLUCK_INLINE float pluck_f32(const uint8_t* p) {
  union {
    uint32_t u;
    float f;
  } v;
  v.u = pluck_u32(p);
  return v.f;
}

TWILL_PLUCK_INLINE bool pluck_magic_ok(const uint8_t* data, size_t size) {
  if (size < kPluckHeaderBytes) return false;
  static const char magic[8] = {'T', 'W', 'P', 'L', 'K', '0', '0', '1'};
  for (int i = 0; i < 8; ++i)
    if (data[i] != uint8_t(magic[i])) return false;
  return true;
}

TWILL_PLUCK_INLINE uint32_t pluck_span_count(const uint8_t* data) { return pluck_u32(data + 8); }

TWILL_PLUCK_INLINE bool pluck_tape_ok(const uint8_t* data, size_t size, uint32_t& count) {
  if (!pluck_magic_ok(data, size)) return false;
  count = pluck_span_count(data);
  if (count == 0 || count > kPluckMaxSpans) return false;
  return size == kPluckHeaderBytes + size_t(count) * kPluckSpanBytes;
}

TWILL_PLUCK_INLINE void read_pluck_span(const uint8_t* data, uint32_t index, PluckSpan& s) {
  const uint8_t* p = data + kPluckHeaderBytes + size_t(index) * kPluckSpanBytes;
  s.job = pluck_i32(p + 0);
  s.clock = pluck_u32(p + 4);
  s.n = pluck_i32(p + 8);
  s.size = pluck_i32(p + 12);
  s.gate = pluck_i32(p + 16);
  s.quiet = pluck_i32(p + 20);
  s.started = pluck_u32(p + 24);
  s.note = pluck_f32(p + 28);
  s.harmonics = pluck_f32(p + 32);
  s.timbre = pluck_f32(p + 36);
  s.morph = pluck_f32(p + 40);
  s.decay = pluck_f32(p + 44);
  s.lpg_colour = pluck_f32(p + 48);
  s.fm_amount = pluck_f32(p + 52);
  s.timbre_amount = pluck_f32(p + 56);
  s.morph_amount = pluck_f32(p + 60);
  s.use_lpg = pluck_i32(p + 64) != 0;
  s.engine = pluck_i32(p + 68);
  s.arp_step = pluck_f32(p + 72);
  s.level = pluck_f32(p + 76);
  s.envelope = pluck_f32(p + 80);
  s.gl = pluck_f32(p + 84);
  s.gr = pluck_f32(p + 88);
  s.section = pluck_u32(p + 92);
}

}
