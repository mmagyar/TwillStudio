#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

#include "../ChordsTape.h"

#include "engine/Neon.h"
#include "plaits/dsp/voice.h"

#define private public
#include "engine/PlaitsVoice.h"
#undef private

#include "engine/WaveGroup.h"

extern "C" void semihost_write0(const char* text);
extern "C" {
int __stack_chk_guard = 0;
void __stack_chk_fail() { for (;;) {} }
int raise(int) { return 0; }
}
extern "C" __attribute__((noinline)) void chords_measured() {
  asm volatile("" ::: "memory");
}
extern "C" __attribute__((noinline, section(".perf_kernel"))) float powf(float x, float) {
  return x;
}
extern "C" __attribute__((noinline, section(".perf_kernel"))) float __expf(float x) {
  return x;
}

extern "C" __attribute__((noinline, section(".perf_kernel"))) float __fmodf(float x, float) {
  return x;
}
extern "C" __attribute__((noinline, section(".perf_kernel"))) float __ieee754_expf(float x) {
  return x;
}

extern "C" __attribute__((noinline, section(".perf_kernel"))) float __ieee754_fmodf(float x, float) {
  return x;
}
extern "C" __attribute__((noinline, section(".perf_kernel"))) float expf(float x) {
  return x;
}

extern "C" __attribute__((noinline, section(".perf_kernel"))) float fmodf(float x, float) {
  return x;
}

namespace {

using twill::MacroParams;
using twill::PlaitsVoice;
using twill::perf_case::ChordsBlock;
using twill::perf_case::kChordsBlock;
using twill::perf_case::kChordsContinuationFrames;
using twill::perf_case::kChordsLegatoOn;
using twill::perf_case::kChordsMainBlocks;
using twill::perf_case::kChordsMainFrames;
using twill::perf_case::kChordsNewSpan;
using twill::perf_case::kChordsNoteOff;
using twill::perf_case::kChordsNoteOn;
using twill::perf_case::kChordsTotalBlocks;
using twill::perf_case::kChordsVoices;

extern "C" const ChordsBlock perf_chords_start[];
extern "C" const unsigned char perf_chords_end[];

alignas(16) unsigned char g_voice_storage[kChordsVoices][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_scalar_storage[kChordsVoices][sizeof(PlaitsVoice)];
alignas(16) float g_main[kChordsVoices][2][kChordsMainFrames];
alignas(16) float g_cont[kChordsVoices][2][kChordsContinuationFrames];

__attribute__((always_inline)) inline void apply_events(PlaitsVoice** voices, const ChordsBlock& block) {
  for (int v = 0; v < kChordsVoices; ++v) {
    const uint8_t event = block.events[v];
    if (event & kChordsNoteOff) voices[v]->note_off();
    if (event & kChordsNoteOn) voices[v]->note_on();
    if (event & kChordsLegatoOn) voices[v]->legato_on();
  }
}

__attribute__((always_inline)) inline MacroParams params_for(const ChordsBlock& block, int voice) {
  MacroParams p;
  p.engine = 13;
  p.note = block.note[voice];
  p.harmonics = block.harmonics;
  p.timbre = block.timbre;
  p.morph = block.morph;
  p.decay = block.decay;
  p.lpg_colour = block.lpg_colour;
  p.fm_amount = 0;
  p.timbre_amount = 0;
  p.morph_amount = 0;
  p.use_lpg = true;
  p.level = 1;
  p.envelope = 1;
  p.arp_step = 0;
  return p;
}

bool identical_float(float a, float b) {
  uint32_t x = 0, y = 0;
  std::memcpy(&x, &a, sizeof x);
  std::memcpy(&y, &b, sizeof y);
  return x == y;
}

uint64_t digest_bytes(uint64_t hash, const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

__attribute__((noinline, section(".perf_kernel"))) void render_main(
    PlaitsVoice** voices, plaits::WaveGroup& waves, const ChordsBlock* tape) {
  for (int b = 0; b < kChordsMainBlocks; ++b) {
    const ChordsBlock& block = tape[b];
    if (block.flags & kChordsNewSpan) new (&waves) plaits::WaveGroup;
    apply_events(voices, block);
    MacroParams param_storage[kChordsVoices];
    MacroParams* params[kChordsVoices];
    PlaitsVoice* synth[kChordsVoices];
    float gl[kChordsVoices], gr[kChordsVoices], peak[kChordsVoices];
    float* left[kChordsVoices];
    float* right[kChordsVoices];
    for (int v = 0; v < kChordsVoices; ++v) {
      param_storage[v] = params_for(block, v);
      params[v] = &param_storage[v];
      synth[v] = voices[v];
      gl[v] = block.gl[v];
      gr[v] = block.gr[v];
      left[v] = &g_main[v][0][b * kChordsBlock];
      right[v] = &g_main[v][1][b * kChordsBlock];
    }
    PlaitsVoice::render_group(waves, synth, params, kChordsVoices, gl, gr, &left, &right, &peak,
                              (block.flags & kChordsNewSpan) == 0, nullptr);
  }
}

}  // namespace

extern "C" int guest_main() {
  if (size_t(perf_chords_end - reinterpret_cast<const unsigned char*>(perf_chords_start)) !=
      size_t(twill::perf_case::kChordsCases) * size_t(kChordsTotalBlocks) * sizeof(ChordsBlock)) {
    semihost_write0("chords_error=tape_size\n");
    return 1;
  }
  const ChordsBlock* tape = perf_chords_start + CHORDS_CASE * kChordsTotalBlocks;
  PlaitsVoice* voices[kChordsVoices];
  for (int v = 0; v < kChordsVoices; ++v) {
    voices[v] = new (g_voice_storage[v]) PlaitsVoice();
    voices[v]->seed_random(0x21u + uint32_t(v) * 0x9E3779B9u);
  }
  plaits::WaveGroup waves;
  render_main(voices, waves, tape);
  chords_measured();
  for (int b = kChordsMainBlocks; b < kChordsTotalBlocks; ++b) {
    const ChordsBlock& block = tape[b];
    if (block.flags & kChordsNewSpan) new (&waves) plaits::WaveGroup;
    apply_events(voices, block);
    MacroParams param_storage[kChordsVoices];
    MacroParams* params[kChordsVoices];
    PlaitsVoice* synth[kChordsVoices];
    float gl[kChordsVoices], gr[kChordsVoices], peak[kChordsVoices];
    float* left[kChordsVoices];
    float* right[kChordsVoices];
    const int offset = (b - kChordsMainBlocks) * kChordsBlock;
    for (int v = 0; v < kChordsVoices; ++v) {
      param_storage[v] = params_for(block, v);
      params[v] = &param_storage[v];
      synth[v] = voices[v];
      gl[v] = block.gl[v];
      gr[v] = block.gr[v];
      left[v] = &g_cont[v][0][offset];
      right[v] = &g_cont[v][1][offset];
    }
    PlaitsVoice::render_group(waves, synth, params, kChordsVoices, gl, gr, &left, &right, &peak,
                              (block.flags & kChordsNewSpan) == 0, nullptr);
  }

  PlaitsVoice* scalar[kChordsVoices];
  for (int v = 0; v < kChordsVoices; ++v) {
    scalar[v] = new (g_scalar_storage[v]) PlaitsVoice();
    scalar[v]->seed_random(0x21u + uint32_t(v) * 0x9E3779B9u);
  }
  for (int b = 0; b < kChordsTotalBlocks; ++b) {
    const ChordsBlock& block = tape[b];
    apply_events(scalar, block);
    const int offset = (b < kChordsMainBlocks ? b : b - kChordsMainBlocks) * kChordsBlock;
    const bool main = b < kChordsMainBlocks;
    for (int v = 0; v < kChordsVoices; ++v) {
      const MacroParams p = params_for(block, v);
      float out[kChordsBlock], aux[kChordsBlock];
      scalar[v]->render(p, out, aux, kChordsBlock);
      float* expected_l = main ? &g_main[v][0][offset] : &g_cont[v][0][offset];
      float* expected_r = main ? &g_main[v][1][offset] : &g_cont[v][1][offset];
      for (int i = 0; i < kChordsBlock; ++i) {
        const float l = out[i] * block.gl[v];
        const float r = out[i] * block.gr[v];
        if (!identical_float(l, expected_l[i]) || !identical_float(r, expected_r[i])) {
          semihost_write0("chords_error=scalar_mismatch\n");
          return 1;
        }
      }
    }
  }

  uint64_t hash = 1469598103934665603ull;
  hash = digest_bytes(hash, g_main, sizeof g_main);
  hash = digest_bytes(hash, g_cont, sizeof g_cont);
  char text[32] = "guest_digest=";
  for (int i = 0; i < 16; ++i) text[13 + i] = "0123456789abcdef"[(hash >> (60 - 4 * i)) & 15];
  text[29] = '\n';
  text[30] = 0;
  semihost_write0(text);
  return 0;
}
