#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#include "plaits/dsp/engine/chord_engine.h"

namespace {

constexpr int kBlock = 12;
constexpr int kBlocksAfter = 24;
constexpr int kBlocksFirst = 200;
constexpr int kBlocksToSilence = 2000;

struct Chord {
  alignas(16) char memory[16384] = {};
  plaits::ChordEngine engine;

  Chord() {
    stmlib::BufferAllocator allocator(memory, sizeof memory);
    engine.Init(&allocator);
    engine.Reset();
  }

  void render(const plaits::EngineParameters& parameters, float* out, float* aux) {
    bool enveloped = false;
    engine.Render(parameters, out, aux, kBlock, &enveloped);
  }
};

struct Change {
  const char* name;
  float morph_before, morph_after, timbre_before, timbre_after;
  int transpose = 0;
  float first_timbre = 0;
};

constexpr Change kChanges[] = {
    {"timbre-saw", 0.0f, 0.0f, 0.0f, 0.3f},  {"timbre-mixed", 0.4f, 0.4f, 0.0f, 1.0f},
    {"timbre-wave", 0.8f, 0.8f, 0.0f, 1.0f}, {"timbre-top", 0.95f, 0.95f, 0.0f, 0.3f},
    {"morph-up", 0.0f, 0.9f, 0.4f, 0.4f},    {"morph-down", 0.9f, 0.0f, 0.4f, 0.4f},
    {"pitch-saw", 0.0f, 0.0f, 0.0f, 0.3f, 7},
    {"pitch-wave", 0.8f, 0.8f, 0.0f, 1.0f, -5},
    {"repeat-saw", 0.0f, 0.0f, 0.0f, 0.3f, 0, 0.3f},
    {"repeat-wave", 0.8f, 0.8f, 0.0f, 1.0f, 0, 1.0f},
};

void wake(const Change& change, int note, int held, bool click) {
  auto both = std::make_unique<Chord>();
  auto main_only = std::make_unique<Chord>();
  plaits::EngineParameters parameters = {};
  parameters.harmonics = 0.5f;
  float expected[kBlock], actual[kBlock], aux[kBlock];
  float before = 0, after = 0, peak = 0;
  int frames = 0;
  const int start = change.first_timbre > 0 ? -kBlocksFirst - kBlocksToSilence : 0;
  for (int block = start; block < held + kBlocksAfter; ++block) {
    parameters.note = float(note + (block < held / 2 ? 0 : change.transpose));
    parameters.morph = block < held ? change.morph_before : change.morph_after;
    parameters.timbre = block < held ? change.timbre_before : change.timbre_after;
    if (block < start + kBlocksFirst) parameters.timbre = change.first_timbre;
    both->render(parameters, expected, aux);
    main_only->render(parameters, actual, nullptr);
    if (click && block == held) actual[0] += 0.5f;
    if (block < held / 2) continue;
    for (int i = 0; i < kBlock; ++i, ++frames) {
      float& difference = block < held ? before : after;
      difference = std::max(difference, std::fabs(actual[i] - expected[i]));
      peak = std::max(peak, std::fabs(expected[i]));
    }
  }
  std::printf("wake %s %d %d %d %.9f %.9f %.9f\n", change.name, note, held, frames, double(peak), double(before),
              double(after));
}

template <typename Sound, typename Silence>
void oscillator(const char* name, int note, int held, Sound sound, Silence silence) {
  constexpr int kSounds = 3;
  const float base = plaits::NoteToFrequency(float(note));
  float expected[kBlock], actual[kBlock];
  float before = 0, after = 0, peak = 0;
  int frames = 0, silent_blocks = 0;
  for (int block = 0; block < kSounds * (kBlocksAfter + held); ++block) {
    const int at = block % (kBlocksAfter + held);
    const bool sounding = at < kBlocksAfter;
    const float frequency = base * (at < kBlocksAfter + held / 2 ? 1.0f : 1.5f);
    std::fill(expected, expected + kBlock, 0.0f);
    std::fill(actual, actual + kBlock, 0.0f);
    const float gain = sounding ? 0.25f : 0.0f;
    sound(0, frequency, gain, expected);
    if (sounding || !silence(frequency))
      sound(1, frequency, gain, actual);
    else
      ++silent_blocks;
    for (int i = 0; i < kBlock; ++i, ++frames) {
      float& difference = sounding ? after : before;
      difference = std::max(difference, std::fabs(actual[i] - expected[i]));
      peak = std::max(peak, std::fabs(expected[i]));
    }
  }
  if (silent_blocks < kSounds * held / 2) return;
  std::printf("wake %s %d %d %d %.9f %.9f %.9f\n", name, note, held, frames, double(peak), double(before),
              double(after));
}

constexpr int kWaveFrames = 128;
constexpr int kWaves = 15;

void oscillators(int note, int held) {
  static int16_t waves[kWaves][kWaveFrames + 4];
  const int16_t* table[kWaves];
  for (int wave = 0; wave < kWaves; ++wave) {
    for (int i = 0; i < kWaveFrames + 4; ++i) {
      const float turn = 6.2831853f * float(i % kWaveFrames) / kWaveFrames;
      waves[wave][i] = int16_t(12000 * std::sin(turn) + 3000 * std::sin(float(1 + wave % 5) * turn));
    }
    table[wave] = waves[wave];
  }
  constexpr float kWaveform = 0.4f;
  auto wave = std::make_unique<plaits::WavetableOscillator<kWaveFrames, kWaves>[]>(2);
  wave[0].Init();
  wave[1].Init();
  oscillator(
      "again-wave", note, held,
      [&](int i, float frequency, float gain, float* out) {
        if (i == 1) wave[1].Resume(table);
        wave[i].Render(frequency, gain, kWaveform, table, out, kBlock);
      },
      [&](float frequency) {
        if (!wave[1].Silent()) return false;
        wave[1].Skip(frequency, kWaveform, kBlock);
        return true;
      });
  constexpr float kRegistration[7] = {0.33f, 0, 0.33f, 0, 0.33f, 0, 0};
  auto saw = std::make_unique<plaits::StringSynthOscillator[]>(2);
  saw[0].Init();
  saw[1].Init();
  oscillator(
      "again-saw", note, held,
      [&](int i, float frequency, float gain, float* out) {
        saw[i].Render(frequency, kRegistration, gain, out, kBlock);
      },
      [&](float frequency) {
        if (!saw[1].Silent()) return false;
        saw[1].Skip(frequency, kBlock);
        return true;
      });
}

}

int main(int argc, char** argv) {
  const bool click = argc > 1 && std::strcmp(argv[1], "click") == 0;
  for (const Change& change : kChanges)
    for (const int note : {24, 36, 48, 72})
      for (const int held : {400, 407, 431}) wake(change, note, held, click);
  for (const int note : {24, 36, 48, 72})
    for (const int held : {40, 47, 53}) oscillators(note, held);
  std::printf("end\n");
}
