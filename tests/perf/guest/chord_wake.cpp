#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

#include "plaits/dsp/engine/chord_engine.h"

namespace {

constexpr int kBlock = 12;
constexpr int kBlocksAfter = 24;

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
};

constexpr Change kChanges[] = {
    {"timbre-saw", 0.0f, 0.0f, 0.0f, 0.3f},  {"timbre-mixed", 0.4f, 0.4f, 0.0f, 1.0f},
    {"timbre-wave", 0.8f, 0.8f, 0.0f, 1.0f}, {"timbre-top", 0.95f, 0.95f, 0.0f, 0.3f},
    {"morph-up", 0.0f, 0.9f, 0.4f, 0.4f},    {"morph-down", 0.9f, 0.0f, 0.4f, 0.4f},
};

void wake(const Change& change, int note, int held, bool click) {
  auto both = std::make_unique<Chord>();
  auto main_only = std::make_unique<Chord>();
  plaits::EngineParameters parameters = {};
  parameters.note = float(note);
  parameters.harmonics = 0.5f;
  float expected[kBlock], actual[kBlock], aux[kBlock];
  float before = 0, after = 0, peak = 0;
  int frames = 0;
  for (int block = 0; block < held + kBlocksAfter; ++block) {
    parameters.morph = block < held ? change.morph_before : change.morph_after;
    parameters.timbre = block < held ? change.timbre_before : change.timbre_after;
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

}

int main(int argc, char** argv) {
  const bool click = argc > 1 && std::strcmp(argv[1], "click") == 0;
  for (const Change& change : kChanges)
    for (const int note : {24, 36, 48, 72})
      for (const int held : {400, 407, 431}) wake(change, note, held, click);
  std::printf("end\n");
}
