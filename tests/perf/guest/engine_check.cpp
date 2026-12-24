#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>

#include "engine/Engine.h"
#include "engine/PlaitsVoice.h"
#include "engine/PluckBatch.h"
#include "engine/Snapshot.h"
#include "engine/VoiceDsp.h"
#include "perf/Counters.h"

extern "C" void semihost_write0(const char*);
extern "C" void engine_render_span_call(twill::Engine* engine, int k, int n, bool grid_start, bool grid_end,
                                        float glide_step, int start) asm("_ZN5twill6Engine11render_spanEiibbfi");

namespace {

using twill::Engine;
using twill::MacroParams;
using twill::PlaitsVoice;
using twill::PluckGridBatch;
using twill::PluckSpanBatch;

static char g_text[160];

__attribute__((noinline)) void append_char(char*& p, char c) { *p++ = c; }
__attribute__((noinline)) void append_str(char*& p, const char* s) {
  for (int i = 0; s[i]; ++i) *p++ = s[i];
}
__attribute__((noinline)) void append_num(char*& p, unsigned long long v) {
  char digits[24];
  int n = 0;
  do {
    digits[n++] = char('0' + v % 10);
    v /= 10;
  } while (v);
  while (n--) *p++ = digits[n];
}
__attribute__((noinline)) void print_error(const char* label, int stage) {
  char* p = g_text;
  append_str(p, "pluck_engine_error=");
  append_str(p, label);
  append_char(p, ':');
  append_num(p, static_cast<unsigned long long>(stage));
  append_str(p, "\n");
  volatile char* tail = p;
  tail[0] = 0;
  semihost_write0(g_text);
}

alignas(16) unsigned char g_engine_storage[9][sizeof(Engine)];
alignas(16) unsigned char g_voice_storage[2][sizeof(PlaitsVoice)];
alignas(16) float g_out[2 * 192];
alignas(16) float g_ref[192];
alignas(16) float g_ref_aux[192];
alignas(16) float g_ref_stereo[2 * 192];
alignas(16) float g_span_main[12];

struct RefState {
  uint64_t released;
  int64_t gate;
  int quiet;
  bool retired;
};

twill::SnapTrack make_track_for(float harmonics, int engine, twill::FilterType filter) {
  twill::SnapTrack track;
  track.instrument = twill::InstrumentType::Macro;
  track.voices = 1;
  track.macro.engine = engine;
  track.macro.harmonics = harmonics;
  track.macro.timbre = 0.5f;
  track.macro.morph = 0.5f;
  track.macro.decay = 0.5f;
  track.macro.lpg_colour = 0.5f;
  track.macro.fm_amount = 0;
  track.macro.timbre_amount = 0;
  track.macro.morph_amount = 0;
  track.tone.amp_mode = 0;
  track.tone.filter = filter;
  track.level = 1;
  track.pan = -1;
  return track;
}

twill::SnapTrack make_track(float harmonics) {
  return make_track_for(harmonics, 19, twill::FilterType::Off);
}

MacroParams reference_params(float harmonics) {
  MacroParams p;
  p.engine = 19;
  p.note = 84;
  p.harmonics = harmonics;
  p.timbre = 0.5f;
  p.morph = 0.5f;
  p.decay = 0.5f;
  p.lpg_colour = 0.5f;
  p.fm_amount = 0;
  p.timbre_amount = 0;
  p.morph_amount = 0;
  p.use_lpg = true;
  p.level = 1;
  p.envelope = 1;
  p.arp_step = float(60.0 * 48000.0 / (120.0 * twill::arp_steps_per_beat(twill::ArpRate::Sixteenth)));
  return p;
}

Engine* make_engine_for(int slot, float harmonics, int model, twill::FilterType filter) {
  Engine* engine = new (g_engine_storage[slot]) Engine(2);
  auto snapshot = std::make_unique<twill::Snapshot>();
  snapshot->tracks.push_back(make_track_for(harmonics, model, filter));
  engine->submit(std::move(snapshot));
  engine->start_workers(0, nullptr, nullptr, true);
  engine->audition(0, 84, 1.0f);
  return engine;
}

Engine* make_engine(int slot, float harmonics) {
  return make_engine_for(slot, harmonics, 19, twill::FilterType::Off);
}

bool has_variation(const float* values, int count) {
  for (int i = 1; i < count; ++i) {
    if (values[i] != values[0]) return true;
  }
  return false;
}

constexpr float kLargestPluckDifference = 1e-4f;

int engine_grouped_check() {
  Engine* engine = make_engine(0, 0.5f);
  twill::perf::reset();
  engine->render(g_out, 192, false);
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 8) return 1;
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 8) return 2;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 2) return 3;
  if (twill::perf::read(twill::perf::kPluckFallbackWarmup) != 7) return 4;
  if (twill::perf::read(twill::perf::kPluckFallbackNoise) != 1) return 5;
  if (twill::perf::read(twill::perf::kPluckFallbackTrigger) != 0) return 6;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 0) return 7;
  PlaitsVoice* voice = new (g_voice_storage[0]) PlaitsVoice();
  voice->seed_random(0x21u);
  voice->note_on();
  const MacroParams p = reference_params(0.5f);
  RefState state = {0, 100000, 0, false};
  int n = 0;
  const float gain = 102.0f / 127.0f;
  const float gl = 1.0f * gain;
  PluckSpanBatch batch;
  batch.render_span(*voice, p, 0, state, 0, 16, 12, 0, g_span_main,
                    [&](int, uint64_t, const PluckGridBatch::Input&, const float* mono) {
    for (int i = 0; i < 12; ++i) g_ref[n++] = mono[i] * gl;
    return true;
  });
  if (n != 192) return 8;
  for (int i = 0; i < 192; ++i) {
    if (!(std::fabs(g_out[2 * i] - g_ref[i]) <= kLargestPluckDifference)) return 9;
    if (g_out[2 * i + 1] != 0.0f) return 10;
  }
  if (!has_variation(g_ref, 192)) return 11;
  return 0;
}

int engine_scalar_fallback_check() {
  Engine* engine = make_engine(1, 0.5f);
  twill::perf::reset();
  for (int pos = 0; pos < 192; pos += 6) engine->render(g_out + 2 * pos, 6, false);
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 16) return 1;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 16) return 2;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 0) return 3;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 0) return 4;
  PlaitsVoice* voice = new (g_voice_storage[1]) PlaitsVoice();
  voice->seed_random(0x21u);
  voice->note_on();
  const MacroParams p = reference_params(0.5f);
  voice->render(p, g_ref, g_ref_aux, 192);
  const float gl = 102.0f / 127.0f;
  for (int i = 0; i < 192; ++i) {
    if (g_out[2 * i] != g_ref[i] * gl) return 5;
    if (g_out[2 * i + 1] != 0.0f) return 6;
  }
  if (!has_variation(g_ref, 192)) return 7;
  return 0;
}

int engine_non_pluck_check() {
  Engine* split = make_engine_for(5, 0.5f, 8, twill::FilterType::Off);
  twill::perf::reset();
  for (int pos = 0; pos < 192; pos += 6) split->render(g_out + 2 * pos, 6, false);
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 0) return 1;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 0) return 2;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 0) return 3;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 0) return 4;
  if (twill::perf::read(twill::perf::kPluckFallbackWarmup) != 0) return 5;
  Engine* whole = make_engine_for(7, 0.5f, 8, twill::FilterType::Off);
  twill::perf::reset();
  whole->render(g_out, 192, false);
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 0) return 6;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 0) return 7;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 0) return 8;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 0) return 9;
  if (twill::perf::read(twill::perf::kPluckFallbackWarmup) != 0) return 10;
  if (!has_variation(g_out, 2 * 192)) return 11;
  return 0;
}

int engine_filter_grouped_check() {
  constexpr float kLargestDifference = 2e-6f;
  Engine* engine = make_engine_for(6, 0.5f, 19, twill::FilterType::LowHighPass);
  twill::perf::reset();
  engine->render(g_out, 192, false);
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 8) return 1;
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 8) return 2;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 0) return 3;
  if (!has_variation(g_out, 2 * 192)) return 4;
  Engine* unfiltered = make_engine_for(8, 0.5f, 19, twill::FilterType::Off);
  unfiltered->render(g_ref_stereo, 192, false);
  const auto coefficients =
      twill::compute_tone_filter(make_track_for(0.5f, 19, twill::FilterType::LowHighPass).tone, 48000);
  stmlib::Svf low, high;
  low.Init();
  high.Init();
  low.set_g_r_h(coefficients.svf.g, coefficients.svf.r, coefficients.svf.h);
  high.set_g_r_h(coefficients.hp.g, coefficients.hp.r, coefficients.hp.h);
  for (int i = 0; i < 192; ++i) {
    const float expected = high.Process<stmlib::FILTER_MODE_HIGH_PASS>(
        low.Process<stmlib::FILTER_MODE_LOW_PASS>(g_ref_stereo[2 * i]));
    if (std::fabs(g_out[2 * i] - expected) > kLargestDifference) return 5;
    if (g_out[2 * i + 1] != 0) return 6;
  }
  return 0;
}

int engine_low_harmonics_check() {
  Engine* engine = make_engine(2, 0.2f);
  twill::perf::reset();
  engine->render(g_out, 192, false);
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 16) return 1;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 16) return 2;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 0) return 3;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 0) return 4;
  PlaitsVoice* voice = new (g_voice_storage[0]) PlaitsVoice();
  voice->seed_random(0x21u);
  voice->note_on();
  const MacroParams p = reference_params(0.2f);
  RefState state = {0, 100000, 0, false};
  int n = 0;
  const float gl = 102.0f / 127.0f;
  PluckSpanBatch batch;
  batch.render_span(*voice, p, 0, state, 0, 16, 12, 0, g_span_main,
                    [&](int, uint64_t, const PluckGridBatch::Input&, const float* mono) {
    for (int i = 0; i < 12; ++i) g_ref[n++] = mono[i] * gl;
    return true;
  });
  if (n != 192) return 5;
  for (int i = 0; i < 192; ++i) {
    if (g_out[2 * i] != g_ref[i]) return 6;
    if (g_out[2 * i + 1] != 0.0f) return 7;
  }
  return 0;
}

int engine_resumed_check() {
  Engine* engine = make_engine(3, 0.5f);
  engine->render(g_out, 192, false);
  twill::perf::reset();
  engine_render_span_call(engine, 0, 12, true, true, 0.5f, 3);
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 13) return 1;
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 0) return 2;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 2) return 3;
  return 0;
}

int engine_resumed_scalar_check() {
  Engine* engine = make_engine(4, 0.2f);
  engine->render(g_out, 192, false);
  twill::perf::reset();
  engine_render_span_call(engine, 0, 12, true, true, 0.5f, 3);
  if (twill::perf::read(twill::perf::kPluckScalarGrids) != 13) return 1;
  if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) != 13) return 2;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) != 0) return 3;
  if (twill::perf::read(twill::perf::kPluckGroupAttempts) != 0) return 4;
  return 0;
}

}

extern "C" int guest_main() {
  int stage = engine_grouped_check();
  if (stage != 0) {
    print_error("grouped", stage);
    return 0;
  }
  stage = engine_scalar_fallback_check();
  if (stage != 0) {
    print_error("scalar", stage);
    return 0;
  }
  stage = engine_non_pluck_check();
  if (stage != 0) {
    print_error("non_pluck", stage);
    return 0;
  }
  stage = engine_filter_grouped_check();
  if (stage != 0) {
    print_error("filter", stage);
    return 0;
  }
  stage = engine_low_harmonics_check();
  if (stage != 0) {
    print_error("low", stage);
    return 0;
  }
  stage = engine_resumed_check();
  if (stage != 0) {
    print_error("resumed", stage);
    return 0;
  }
  stage = engine_resumed_scalar_check();
  if (stage != 0) {
    print_error("resumed_scalar", stage);
    return 0;
  }
  char* p = g_text;
  append_str(p, "pluck_engine_ok=1\n");
  volatile char* tail = p;
  tail[0] = 0;
  semihost_write0(g_text);
  return 0;
}
