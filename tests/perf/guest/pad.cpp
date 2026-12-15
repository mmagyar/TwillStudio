#include <cstdint>
#include "plaits/dsp/oscillator/string_synth_oscillator.h"

extern "C" void semihost_write0(const char*);
extern "C" __attribute__((noinline)) void pad_measured() {
  asm volatile("" ::: "memory");
}

namespace {
using Osc = plaits::StringSynthOscillator;
using State = Osc::FourVoices;
struct Block {
  float frequency[4], registration[7];
  uint32_t size;
};
extern "C" const Block perf_pad_start[];
extern "C" const unsigned char perf_pad_end[];
constexpr int blocks = 4000, total = blocks + 86;
constexpr int voices = PAD_CASE == 2 ? 3 : 1;
constexpr int frames = 48000 + 1024;
struct Stereo {
  float left[frames], right[frames];
};
Stereo audio[voices];
State states[voices];

__attribute__((noinline, section(".perf_kernel"))) void initialize(State& state) {
  Osc osc;
  osc.Init();
  for (int i = 0; i < 4; ++i) osc.Store(state, i);
}

__attribute__((noinline, section(".perf_kernel"))) void render(
    State& state, const Block& block, float* left, float* right) {
  if (Osc::RenderFour(block.frequency, block.registration, left, right, block.size, state)) return;
  std::fill_n(left, block.size, 0.f);
  std::fill_n(right, block.size, 0.f);
  for (int i = 0; i < 4; ++i) {
    Osc osc;
    osc.Load(state, i);
    const float gain = std::clamp(4.f - block.frequency[i] * 32.f, 0.f, 1.f);
    osc.Render(block.frequency[i], block.registration, gain * 0.25f, i & 1 ? right : left, block.size);
    osc.Store(state, i);
  }
}

bool identical(const void* a, const void* b, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(a);
  for (size_t i = 0; i < size; ++i)
    if (bytes[i] != static_cast<const uint8_t*>(b)[i]) return false;
  return true;
}

bool matches(const State& state, const State& scalar) {
  return identical(&state.phase, &scalar.phase, sizeof state.phase);
}
}

extern "C" int guest_main() {
  if (uintptr_t(perf_pad_end) - uintptr_t(perf_pad_start) != 5 * total * sizeof(Block)) return 1;
  const Block* tape = perf_pad_start + PAD_CASE * total;
  for (int v = 0; v < voices; ++v) {
    initialize(states[v]);
    for (int b = 0; b < blocks; ++b) {
      const auto& block = tape[v * total + b];
      if (block.size != 12) return 1;
      render(states[v], block, audio[v].left + b * 12, audio[v].right + b * 12);
    }
  }
  pad_measured();
  for (int v = 0; v < voices; ++v) {
    Osc scalar[4];
    for (auto& osc : scalar) osc.Init();
    State expected{};
    int pos = 0;
    for (int b = 0; b < total; ++b) {
      const auto& block = tape[v * total + b];
      if (!block.size || block.size > 12 || pos + block.size > frames) return 1;
      float left[12]{}, right[12]{};
      for (int i = 0; i < 4; ++i) {
        const float gain = std::clamp(4.f - block.frequency[i] * 32.f, 0.f, 1.f);
        scalar[i].Render(block.frequency[i], block.registration, gain * 0.25f, i & 1 ? right : left, block.size);
        scalar[i].Store(expected, i);
      }
      if (b >= blocks) render(states[v], block, audio[v].left + pos, audio[v].right + pos);
      if (!identical(left, audio[v].left + pos, block.size * sizeof(float)) ||
          !identical(right, audio[v].right + pos, block.size * sizeof(float)) ||
          (b >= blocks - 1 && !matches(states[v], expected))) {
        semihost_write0("pad_error=scalar_mismatch\n");
        return 1;
      }
      pos += block.size;
    }
    if (pos != frames) return 1;
    auto shifted = states[v];
    shifted.phase[0] += shifted.value[0][0];
    if (matches(shifted, expected)) return 1;
  }
  uint64_t hash = 1469598103934665603ull;
  const auto* bytes = reinterpret_cast<const uint8_t*>(audio);
  for (size_t i = 0; i < sizeof audio; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
  char text[32] = "guest_digest=";
  for (int i = 0; i < 16; ++i) text[13 + i] = "0123456789abcdef"[(hash >> (60 - 4 * i)) & 15];
  text[29] = '\n';
  semihost_write0(text);
  return 0;
}
