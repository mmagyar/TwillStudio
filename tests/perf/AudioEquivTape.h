#pragma once
#include <cstddef>
#include <cstdint>

namespace twill::perf_case {

constexpr size_t kAudioEquivHeaderBytes = 16;
constexpr size_t kAudioEquivFixtureBytes = 128;
constexpr uint32_t kAudioEquivFixtureCount = 6;
constexpr int kAudioEquivMainFrames = 4096;
constexpr int kAudioEquivContinuationFrames = 1024;
constexpr int kAudioEquivChannels = 2;

enum AudioEquivKind : int {
  kAudioEquivPluck = 0,
  kAudioEquivPad = 1,
  kAudioEquivChords = 2,
  kAudioEquivSamplerLoop = 3,
  kAudioEquivPanRamp = 4,
  kAudioEquivReleaseTail = 5,
};

struct AudioEquivFixture {
  int kind = 0;
  int voices = 1;
  int instrument = 0;
  int engine = 8;
  float note = 60;
  float harmonics = 0.5f;
  float timbre = 0.5f;
  float morph = 0.5f;
  float decay = 0.5f;
  float lpg_colour = 0.5f;
  float level = 0.8f;
  float pan_start = 0;
  float pan_end = 0;
  float transition_pan = 0;
  float transition_harmonics = 0.5f;
  float transition_morph = 0.5f;
  float loop_start = 0.125f;
  float loop_end = 0.875f;
  int state_transition = 0;
  int pan_lane = 0;
  uint32_t seed = 1;
  int main_frames = kAudioEquivMainFrames;
  int continuation_frames = kAudioEquivContinuationFrames;
  int frame_spans[3] = {3, 4, 5};
  int grid_spans[3] = {3, 4, 5};
  int full_grid_frames = 4032;
  int pan_lane_ticks = 100;
  uint32_t reserved = 0;
};

inline const char* audio_equiv_fixture_name(int kind) {
  switch (kind) {
    case kAudioEquivPluck: return "pluck";
    case kAudioEquivPad: return "pad";
    case kAudioEquivChords: return "chords";
    case kAudioEquivSamplerLoop: return "sampler-loop";
    case kAudioEquivPanRamp: return "pan-ramp";
    case kAudioEquivReleaseTail: return "release-tail";
    default: return "unknown";
  }
}

inline uint32_t audio_equiv_u32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline int32_t audio_equiv_i32(const uint8_t* p) { return static_cast<int32_t>(audio_equiv_u32(p)); }

inline float audio_equiv_f32(const uint8_t* p) {
  union {
    uint32_t u;
    float f;
  } v;
  v.u = audio_equiv_u32(p);
  return v.f;
}

inline bool audio_equiv_tape_ok(const uint8_t* data, size_t size, uint32_t& count) {
  if (size < kAudioEquivHeaderBytes) return false;
  static const char magic[8] = {'T', 'W', 'E', 'Q', '0', '0', '0', '1'};
  for (int i = 0; i < 8; ++i)
    if (data[i] != uint8_t(magic[i])) return false;
  count = audio_equiv_u32(data + 8);
  if (audio_equiv_u32(data + 12) != kAudioEquivFixtureBytes) return false;
  if (count != kAudioEquivFixtureCount) return false;
  return size == kAudioEquivHeaderBytes + size_t(count) * kAudioEquivFixtureBytes;
}

inline void read_audio_equiv_fixture(const uint8_t* data, uint32_t index, AudioEquivFixture& f) {
  const uint8_t* p = data + kAudioEquivHeaderBytes + size_t(index) * kAudioEquivFixtureBytes;
  auto next_int = [&] { int v = audio_equiv_i32(p); p += 4; return v; };
  auto next_float = [&] { float v = audio_equiv_f32(p); p += 4; return v; };
  auto next_u32 = [&] { uint32_t v = audio_equiv_u32(p); p += 4; return v; };
  f.kind = next_int();
  f.voices = next_int();
  f.instrument = next_int();
  f.engine = next_int();
  f.note = next_float();
  f.harmonics = next_float();
  f.timbre = next_float();
  f.morph = next_float();
  f.decay = next_float();
  f.lpg_colour = next_float();
  f.level = next_float();
  f.pan_start = next_float();
  f.pan_end = next_float();
  f.transition_pan = next_float();
  f.transition_harmonics = next_float();
  f.transition_morph = next_float();
  f.loop_start = next_float();
  f.loop_end = next_float();
  f.state_transition = next_int();
  f.pan_lane = next_int();
  f.seed = next_u32();
  f.main_frames = next_int();
  f.continuation_frames = next_int();
  for (int i = 0; i < 3; ++i) f.frame_spans[i] = next_int();
  for (int i = 0; i < 3; ++i) f.grid_spans[i] = next_int();
  f.full_grid_frames = next_int();
  f.pan_lane_ticks = next_int();
  f.reserved = next_u32();
}

}  // namespace twill::perf_case
