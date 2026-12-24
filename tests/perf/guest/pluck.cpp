#include <cmath>
#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <new>

#include "../PluckTape.h"

#include "engine/Neon.h"
#include "engine/PluckBatch.h"
#include "perf/Counters.h"

extern "C" void semihost_write0(const char* text);
extern "C" __attribute__((noinline)) void pluck_begins() {
  asm volatile("" ::: "memory");
}
extern "C" __attribute__((noinline)) void pluck_measured() {
  asm volatile("" ::: "memory");
}
extern "C" {
int __stack_chk_guard = 0;
void __stack_chk_fail() { for (;;) {} }
int raise(int) { return 0; }
__attribute__((noinline, section(".perf_kernel"))) float powf(float x, float) { return x; }
__attribute__((noinline, section(".perf_kernel"))) float expf(float x) { return x; }
__attribute__((noinline, section(".perf_kernel"))) float fmodf(float x, float) { return x; }
}
extern "C" const unsigned char perf_pluck_start[];
extern "C" const unsigned char perf_pluck_end[];

namespace {

using twill::MacroParams;
using twill::PlaitsVoice;
using twill::PluckGridBatch;
using twill::PluckSpanBatch;
using twill::perf_case::kPluckMaxFrames;
using twill::perf_case::kPluckMaxSpans;
using twill::perf_case::PluckSpan;
using twill::perf_case::read_pluck_span;

struct State {
  uint64_t started;
  uint64_t released;
  int64_t gate;
  int quiet;
  bool retired;
};

constexpr float kLargestDifference = 4e-5f;
constexpr float kLargestResumeDifference = 1e-4f;
constexpr int kMostRetiredApart = 4;
alignas(16) unsigned char g_voice_storage[2][8][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_resume_storage[2][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_account_storage[4][2][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_reject_storage[2][sizeof(PlaitsVoice)];
PlaitsVoice* g_voices[2][8] = {};
PluckSpan g_spans[kPluckMaxSpans];
uint32_t g_span_count = 0;
long long g_frames[2][3] = {};
int g_grids[kPluckMaxSpans] = {};
bool g_retired[kPluckMaxSpans] = {};
int g_retired_apart = 0;
alignas(16) float g_output[2][2 * kPluckMaxFrames];

__attribute__((always_inline)) inline void pan_samples(const float* mono, float gl, float gr, float* left,
                                                       float* right, float& peak) {
  twill::neon::pan<true>(mono, mono, gl, gr, left, right, 12, peak);
}

template <bool Scalar>
__attribute__((always_inline)) inline bool replay() {
  State states[8];
  for (int i = 0; i < 8; ++i) {
    states[i].started = ~0ull;
    states[i].released = 0;
    states[i].gate = 0;
    states[i].quiet = 0;
    states[i].retired = false;
  }
  int out_pos = 0;
  bool overflow = false;
  for (uint32_t s = 0; s < g_span_count; ++s) {
    const PluckSpan& e = g_spans[s];
    PlaitsVoice& v = *g_voices[Scalar][e.job];
    State& st = states[e.job];
    MacroParams p;
    p.note = e.note;
    p.harmonics = e.harmonics;
    p.timbre = e.timbre;
    p.morph = e.morph;
    p.decay = e.decay;
    p.lpg_colour = e.lpg_colour;
    p.fm_amount = e.fm_amount;
    p.timbre_amount = e.timbre_amount;
    p.morph_amount = e.morph_amount;
    p.use_lpg = e.use_lpg;
    p.engine = e.engine;
    p.arp_step = e.arp_step;
    p.level = e.level;
    p.envelope = e.envelope;
    if (e.started != st.started) {
      if (st.retired) {
        v.silence_strings();
        v.seed_random(uint32_t(e.started));
      }
      v.note_on();
      st.started = e.started;
      st.released = e.started;
      st.retired = false;
    }
    if (e.section == 1) st.retired = false;
    st.gate = e.gate;
    st.quiet = e.quiet;
    if (Scalar ? st.retired : g_grids[s] == 0) continue;
    int grids = 0;
    PluckSpanBatch batch;
    float main[12];
    const auto on_grid = [&](int, uint64_t grid_clock, const PluckGridBatch::Input&, const float* mono) {
      if (out_pos + 12 > static_cast<int>(kPluckMaxFrames)) {
        overflow = true;
        return false;
      }
      float peak = 0;
      float outl[12], outr[12];
      pan_samples(mono, e.gl, e.gr, outl, outr, peak);
      for (int i = 0; i < 12; ++i) {
        g_output[Scalar][2 * (out_pos + i)] = outl[i];
        g_output[Scalar][2 * (out_pos + i) + 1] = outr[i];
      }
      g_frames[Scalar][e.section] += 12;
      ++grids;
      out_pos += 12;
      if (st.gate > 0) {
        st.gate -= e.n;
        if (st.gate <= 0) {
          st.released = grid_clock;
          v.note_off();
        }
      } else {
        st.quiet = peak < twill::kQuietLevel ? st.quiet + 1 : 0;
        if (st.quiet > twill::kQuietBlocksToFree || grid_clock - st.released > twill::kMaxRingSamples)
          st.retired = true;
      }
      return Scalar ? !st.retired : grids < g_grids[s];
    };
    if (Scalar) {
      float aux[12];
      for (int j = 0; j < e.size; ++j) {
        v.render(p, main, aux, 12);
        if (!on_grid(j, PluckSpanBatch::grid_clock(e.clock, j, e.n), {}, main)) break;
      }
    } else {
      batch.render_span(v, p, e.engine, st, 0, e.size, e.n, e.clock, main, on_grid);
    }
    if (Scalar) {
      g_grids[s] = grids;
      g_retired[s] = st.retired;
    } else {
      g_retired_apart += st.retired != g_retired[s];
      st.retired = g_retired[s];
    }
    if (overflow) break;
  }
  return !overflow;
}

__attribute__((noinline, section(".perf_kernel"))) bool kernel_region() {
  return replay<false>();
}

void append_str(char*& p, const char* s) {
  for (; *s; ++s) *p++ = *s;
}

void append_num(char*& p, long long v) {
  char t[32];
  int n = 0;
  bool neg = v < 0;
  if (neg) v = -v;
  do {
    t[n++] = char('0' + v % 10);
    v /= 10;
  } while (v);
  if (neg) *p++ = '-';
  while (n--) *p++ = t[n];
}

void append_hex(char*& p, uint64_t v) {
  const char* h = "0123456789abcdef";
  for (int i = 0; i < 16; ++i) *p++ = h[(v >> (60 - 4 * i)) & 15];
}

void append_kv(char*& p, const char* key, long long value) {
  append_str(p, key);
  append_num(p, value);
}

void append_hash(char*& p, const char* key, uint64_t value) {
  append_str(p, key);
  append_hex(p, value);
}

const char* const kReasonNames[15] = {
    "pluck_fallback_warmup=",      "pluck_fallback_gate=",      "pluck_fallback_quiet=",
    "pluck_fallback_ring=",        "pluck_fallback_tail=",      "pluck_fallback_retry=",
    "pluck_fallback_unsupported=", "pluck_fallback_trigger=",   "pluck_fallback_noise=",
    "pluck_fallback_unprepared=",  "pluck_fallback_params=",    "pluck_fallback_ratio=",
    "pluck_fallback_noise_amount=", "pluck_fallback_moving=",   "pluck_fallback_short=",
};

const twill::perf::Counter kReasonCounters[15] = {
    twill::perf::kPluckFallbackWarmup,      twill::perf::kPluckFallbackGate,
    twill::perf::kPluckFallbackQuiet,       twill::perf::kPluckFallbackRing,
    twill::perf::kPluckFallbackTail,        twill::perf::kPluckFallbackRetry,
    twill::perf::kPluckFallbackUnsupported, twill::perf::kPluckFallbackTrigger,
    twill::perf::kPluckFallbackNoise,       twill::perf::kPluckFallbackUnprepared,
    twill::perf::kPluckFallbackParams,      twill::perf::kPluckFallbackRatio,
    twill::perf::kPluckFallbackNoiseAmount, twill::perf::kPluckFallbackMoving,
    twill::perf::kPluckFallbackShort,
};

uint64_t hash_samples(uint64_t hash, const float* samples, long long count) {
  const unsigned char* bytes = reinterpret_cast<const unsigned char*>(samples);
  for (size_t i = 0; i < size_t(count) * sizeof(float); ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

uint64_t constant_hash(int blocks, float value) {
  const uint64_t basis = 1469598103934665603ull;
  float values[12];
  for (int i = 0; i < 12; ++i) values[i] = value;
  uint64_t hash = basis;
  for (int i = 0; i < blocks; ++i) hash = hash_samples(hash, values, 12);
  return hash;
}

bool is_silence(uint64_t hash, int blocks) {
  return hash == constant_hash(blocks, 0.0f) || hash == constant_hash(blocks, 1.0f / 32768.0f);
}

MacroParams check_params() {
  MacroParams p;
  p.engine = 19;
  p.note = 60;
  p.harmonics = 0.5f;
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
  return p;
}

State held_state(uint64_t started) {
  State state = {};
  state.started = started;
  state.released = started;
  state.gate = 100000;
  state.quiet = 0;
  state.retired = false;
  return state;
}

__attribute__((noinline)) int resume_check() {
  MacroParams p = check_params();
  p.note = 84;
  PlaitsVoice* grouped_voice = new (g_resume_storage[0]) PlaitsVoice();
  PlaitsVoice* scalar_voice = new (g_resume_storage[1]) PlaitsVoice();
  grouped_voice->seed_random(0x21u);
  scalar_voice->seed_random(0x21u);
  grouped_voice->note_on();
  scalar_voice->note_on();
  State grouped_state = held_state(1000);
  State scalar_state = held_state(1000);
  const uint64_t first_clock = PluckSpanBatch::grid_clock(1000, 3, 12);
  const uint64_t later_clock = PluckSpanBatch::grid_clock(1000, 4, 12);
  if (first_clock != 1036 || later_clock != 1048) return 1;
  const auto first = PluckSpanBatch::make_input(true, grouped_state, 3, 3, 15, 12, first_clock);
  const auto later = PluckSpanBatch::make_input(true, grouped_state, 3, 4, 15, 12, later_clock);
  if (!first.pluck || first.repeat || first.remaining_grids != 12 || first.grid_samples != 12 || first.gate != 100000 ||
      first.quiet != 0 || first.clock != 1036 || first.released != 1000)
    return 2;
  if (!later.pluck || !later.repeat || later.remaining_grids != 11 || later.grid_samples != 12 || later.gate != 100000 ||
      later.quiet != 0 || later.clock != 1048 || later.released != 1000)
    return 3;
  bool inputs_ok = true;
  int resumed_callbacks = 0;
  auto run_span = [&](PluckSpanBatch& batch, PlaitsVoice& voice, State& state, int model, int start, int size,
                      uint64_t clock, float* record, bool resumed) {
    float main[12];
    int grids = 0;
    batch.render_span(voice, p, model, state, start, size, 12, clock, main,
                      [&](int j, uint64_t grid_clock, const PluckGridBatch::Input& input, const float* mono) {
      ++grids;
      if (resumed) ++resumed_callbacks;
      if (j < start || j >= size) inputs_ok = false;
      if (grid_clock != clock + static_cast<uint64_t>(j) * 12) inputs_ok = false;
      if (input.pluck != (model == 19)) inputs_ok = false;
      if (input.repeat != (j != start)) inputs_ok = false;
      if (input.remaining_grids != size - j) inputs_ok = false;
      if (input.grid_samples != 12) inputs_ok = false;
      if (input.gate != state.gate || input.quiet != state.quiet || input.released != state.released)
        inputs_ok = false;
      if (input.clock != grid_clock) inputs_ok = false;
      if (resumed && j == start && grid_clock != 1132) inputs_ok = false;
      std::copy(mono, mono + 12, record + 12 * (j - start));
      return true;
    });
    if (grids != size - start) inputs_ok = false;
  };
  {
    float pre_a[16 * 12], pre_b[16 * 12];
    PluckSpanBatch pre_batch_a, pre_batch_b;
    run_span(pre_batch_a, *grouped_voice, grouped_state, 0, 0, 16, 1000, pre_a, false);
    run_span(pre_batch_b, *scalar_voice, scalar_state, 0, 0, 16, 1000, pre_b, false);
    if (!inputs_ok) return 4;
    if (!std::equal(pre_a, pre_a + 16 * 12, pre_b)) return 5;
  }
  twill::perf::reset();
  const uint64_t grouped_before = twill::perf::read(twill::perf::kPluckGroupedGrids);
  const uint64_t scalar_before = twill::perf::read(twill::perf::kPluckScalarGrids);
  float grouped_out[20 * 12], scalar_out[20 * 12];
  inputs_ok = true;
  resumed_callbacks = 0;
  PluckSpanBatch grouped_batch, scalar_batch;
  run_span(grouped_batch, *grouped_voice, grouped_state, 19, 0, 8, 1000, grouped_out, false);
  run_span(scalar_batch, *scalar_voice, scalar_state, 0, 0, 8, 1000, scalar_out, false);
  run_span(grouped_batch, *grouped_voice, grouped_state, 19, 3, 15, 1096, grouped_out + 8 * 12, true);
  run_span(scalar_batch, *scalar_voice, scalar_state, 0, 3, 15, 1096, scalar_out + 8 * 12, false);
  if (!inputs_ok || resumed_callbacks != 12) return 6;
  float loudest = 0;
  for (const float sample : scalar_out) loudest = std::max(loudest, std::fabs(sample));
  if (loudest < 100 * kLargestResumeDifference) return 7;
  for (int i = 0; i < 20 * 12; ++i)
    if (!(std::fabs(grouped_out[i] - scalar_out[i]) <= kLargestResumeDifference)) return 8;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) - grouped_before != 20) return 9;
  if (twill::perf::read(twill::perf::kPluckScalarGrids) - scalar_before != 0) return 10;
  State long_held_state = held_state(0);
  const uint64_t ring_before = twill::perf::read(twill::perf::kPluckFallbackRing);
  PluckSpanBatch long_held_batch;
  float long_held_out[8 * 12];
  run_span(long_held_batch, *grouped_voice, long_held_state, 19, 0, 8, 600000, long_held_out, false);
  if (!inputs_ok) return 11;
  if (twill::perf::read(twill::perf::kPluckFallbackRing) - ring_before != 0) return 12;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) - grouped_before != 28) return 13;
  return 0;
}

__attribute__((noinline)) int accounting_check() {
  const uint64_t basis = 1469598103934665603ull;
  struct Row {
    float fm;
    float timbre;
    float morph;
    float harmonics;
    bool nonzero;
  };
  const Row rows[4] = {
      {0.5f, 0, 0, 0.5f, true},
      {0, 0.5f, 0, 0.5f, true},
      {0, 0, 0.5f, 0.5f, true},
      {0, 0, 0, 0.2f, false},
  };
  for (int r = 0; r < 4; ++r) {
    MacroParams p = check_params();
    p.fm_amount = rows[r].fm;
    p.timbre_amount = rows[r].timbre;
    p.morph_amount = rows[r].morph;
    p.harmonics = rows[r].harmonics;
    PlaitsVoice* pluck_voice = new (g_account_storage[r][0]) PlaitsVoice();
    PlaitsVoice* scalar_voice = new (g_account_storage[r][1]) PlaitsVoice();
    pluck_voice->seed_random(0x21u);
    scalar_voice->seed_random(0x21u);
    pluck_voice->note_on();
    scalar_voice->note_on();
    State pluck_state = held_state(2000);
    State scalar_state = held_state(2000);
    uint64_t pluck_hash = basis, scalar_hash = basis;
    bool inputs_ok = true;
    auto run = [&](PluckSpanBatch& batch, PlaitsVoice& voice, State& state, int model, int start, int size,
                   uint64_t clock, uint64_t& hash) {
      float main[12];
      int grids = 0;
      batch.render_span(voice, p, model, state, start, size, 12, clock, main,
                        [&](int j, uint64_t grid_clock, const PluckGridBatch::Input& input, const float* mono) {
        ++grids;
        if (j < start || j >= size) inputs_ok = false;
        if (grid_clock != clock + static_cast<uint64_t>(j) * 12) inputs_ok = false;
        if (input.pluck != (model == 19)) inputs_ok = false;
        if (input.repeat != (j != start)) inputs_ok = false;
        if (input.remaining_grids != size - j) inputs_ok = false;
        if (input.grid_samples != 12) inputs_ok = false;
        if (input.gate != state.gate || input.quiet != state.quiet || input.released != state.released)
          inputs_ok = false;
        if (input.clock != grid_clock) inputs_ok = false;
        hash = hash_samples(hash, mono, 12);
        return true;
      });
      if (grids != size - start) inputs_ok = false;
    };
    {
      uint64_t pre_a = basis, pre_b = basis;
      PluckSpanBatch pre_batch_a, pre_batch_b;
      run(pre_batch_a, *pluck_voice, pluck_state, 0, 0, 12, 2000, pre_a);
      run(pre_batch_b, *scalar_voice, scalar_state, 0, 0, 12, 2000, pre_b);
      if (!inputs_ok || pre_a != pre_b) return 100 + r * 20 + 1;
    }
    twill::perf::reset();
    const uint64_t grouped_before = twill::perf::read(twill::perf::kPluckGroupedGrids);
    const uint64_t scalar_before = twill::perf::read(twill::perf::kPluckScalarGrids);
    const uint64_t unsupported_before = twill::perf::read(twill::perf::kPluckFallbackUnsupported);
    const uint64_t attempts_before = twill::perf::read(twill::perf::kPluckGroupAttempts);
    inputs_ok = true;
    PluckSpanBatch pluck_batch, scalar_batch;
    run(pluck_batch, *pluck_voice, pluck_state, 19, 2, 6, 2000, pluck_hash);
    run(scalar_batch, *scalar_voice, scalar_state, 0, 2, 6, 2000, scalar_hash);
    if (!inputs_ok) return 100 + r * 20 + 2;
    if (pluck_hash != scalar_hash) return 100 + r * 20 + 3;
    if (rows[r].nonzero && is_silence(pluck_hash, 4)) return 100 + r * 20 + 4;
    if (twill::perf::read(twill::perf::kPluckGroupedGrids) - grouped_before != 0) return 100 + r * 20 + 5;
    if (twill::perf::read(twill::perf::kPluckScalarGrids) - scalar_before != 4) return 100 + r * 20 + 6;
    if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) - unsupported_before != 4)
      return 100 + r * 20 + 7;
    if (twill::perf::read(twill::perf::kPluckGroupAttempts) - attempts_before != 0) return 100 + r * 20 + 8;
  }
  {
    MacroParams p = check_params();
    PlaitsVoice* pluck_voice = new (g_reject_storage[0]) PlaitsVoice();
    PlaitsVoice* scalar_voice = new (g_reject_storage[1]) PlaitsVoice();
    pluck_voice->seed_random(0x21u);
    scalar_voice->seed_random(0x21u);
    pluck_voice->note_on();
    scalar_voice->note_on();
    State pluck_state = held_state(3000);
    State scalar_state = held_state(3000);
    twill::perf::reset();
    const uint64_t grouped_before = twill::perf::read(twill::perf::kPluckGroupedGrids);
    const uint64_t scalar_before = twill::perf::read(twill::perf::kPluckScalarGrids);
    const uint64_t attempts_before = twill::perf::read(twill::perf::kPluckGroupAttempts);
    const uint64_t noise_before = twill::perf::read(twill::perf::kPluckFallbackNoise);
    const uint64_t trigger_before = twill::perf::read(twill::perf::kPluckFallbackTrigger);
    uint64_t pluck_hash = basis, scalar_hash = basis;
    bool inputs_ok = true;
    auto run = [&](PluckSpanBatch& batch, PlaitsVoice& voice, State& state, int model, uint64_t& hash) {
      float main[12];
      int grids = 0;
      batch.render_span(voice, p, model, state, 0, 8, 12, 3000, main,
                        [&](int j, uint64_t grid_clock, const PluckGridBatch::Input& input, const float* mono) {
        ++grids;
        if (grid_clock != 3000 + static_cast<uint64_t>(j) * 12) inputs_ok = false;
        if (input.pluck != (model == 19)) inputs_ok = false;
        if (input.repeat != (j != 0)) inputs_ok = false;
        if (input.remaining_grids != 8 - j) inputs_ok = false;
        if (input.gate != state.gate || input.quiet != state.quiet || input.released != state.released)
          inputs_ok = false;
        hash = hash_samples(hash, mono, 12);
        return true;
      });
      if (grids != 8) inputs_ok = false;
    };
    PluckSpanBatch pluck_batch, scalar_batch;
    run(pluck_batch, *pluck_voice, pluck_state, 19, pluck_hash);
    run(scalar_batch, *scalar_voice, scalar_state, 0, scalar_hash);
    if (!inputs_ok) return 200;
    if (pluck_hash != scalar_hash) return 201;
    if (twill::perf::read(twill::perf::kPluckGroupedGrids) - grouped_before != 0) return 202;
    if (twill::perf::read(twill::perf::kPluckScalarGrids) - scalar_before != 8) return 203;
    if (twill::perf::read(twill::perf::kPluckGroupAttempts) - attempts_before != 1) return 204;
    if (twill::perf::read(twill::perf::kPluckFallbackNoise) - noise_before != 1) return 205;
    if (twill::perf::read(twill::perf::kPluckFallbackTrigger) - trigger_before != 0) return 206;
  }
  {
    const uint64_t scalar_before = twill::perf::read(twill::perf::kPluckScalarGrids);
    const uint64_t unsupported_before = twill::perf::read(twill::perf::kPluckFallbackUnsupported);
    PluckGridBatch::record_scalar_unsupported();
    if (twill::perf::read(twill::perf::kPluckScalarGrids) - scalar_before != 1) return 301;
    if (twill::perf::read(twill::perf::kPluckFallbackUnsupported) - unsupported_before != 1) return 302;
  }
  return 0;
}
}

extern "C" int guest_main() {
  char text[2048];
  char* p = text;
  const unsigned char* data = perf_pluck_start;
  const size_t bytes = static_cast<size_t>(perf_pluck_end - perf_pluck_start);
  uint32_t count = 0;
  if (!twill::perf_case::pluck_tape_ok(data, bytes, count)) {
    append_str(p, "pluck_error=tape\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  g_span_count = count;
  for (uint32_t i = 0; i < count; ++i) read_pluck_span(data, i, g_spans[i]);
  for (int pass = 0; pass < 2; ++pass)
    for (int i = 0; i < 8; ++i) {
      g_voices[pass][i] = new (g_voice_storage[pass][i]) PlaitsVoice();
      g_voices[pass][i]->seed_random(0x21u + uint32_t(i) * 0x9E3779B9u);
    }
  const bool scalar_fits = replay<true>();
  twill::perf::reset();
  pluck_begins();
  const bool fits = kernel_region();
  pluck_measured();
  if (!scalar_fits || !fits) {
    append_str(p, "pluck_error=frames\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  const long long main_frames = g_frames[1][0];
  const long long cont_frames = g_frames[1][1];
  const long long edge_frames = g_frames[1][2];
  const uint64_t basis = 1469598103934665603ull;
  const long long grouped = static_cast<long long>(twill::perf::read(twill::perf::kPluckGroupedGrids));
  const long long scalar = static_cast<long long>(twill::perf::read(twill::perf::kPluckScalarGrids));
  const long long attempts = static_cast<long long>(twill::perf::read(twill::perf::kPluckGroupAttempts));
  const long long frames = main_frames + cont_frames + edge_frames;
  const float* samples = g_output[1];
  float worst = 0;
  bool close = true;
  for (long long i = 0; i < 2 * frames; ++i) {
    const float difference = std::fabs(samples[i] - g_output[0][i]);
    if (!(difference <= kLargestDifference)) close = false;
    worst = std::max(worst, difference);
  }
  if (g_retired_apart > kMostRetiredApart) {
    append_kv(p, "pluck_error=retired_apart=", g_retired_apart);
    append_str(p, "\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  if (!close || g_frames[0][0] != main_frames || g_frames[0][1] != cont_frames || g_frames[0][2] != edge_frames) {
    append_kv(p, "pluck_error=difference_e-7=", static_cast<long long>(worst * 1e7f));
    append_str(p, "\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  append_hash(p, "guest_digest=", hash_samples(basis, samples, 2 * main_frames));
  append_hash(p, " guest_continuation=", hash_samples(basis, samples + 2 * main_frames, 2 * cont_frames));
  append_hash(p, " guest_edge=", hash_samples(basis, samples + 2 * (main_frames + cont_frames), 2 * edge_frames));
  append_kv(p, " pluck_grouped_grids=", grouped);
  append_kv(p, " pluck_scalar_grids=", scalar);
  append_kv(p, " pluck_grids=", grouped + scalar);
  append_kv(p, " pluck_group_attempts=", attempts);
  for (int r = 0; r < 15; ++r) {
    *p++ = ' ';
    append_str(p, kReasonNames[r]);
    append_num(p, static_cast<long long>(twill::perf::read(kReasonCounters[r])));
  }
  append_kv(p, " pluck_main_frames=", main_frames);
  append_kv(p, " pluck_continuation_frames=", cont_frames);
  append_kv(p, " pluck_edge_frames=", edge_frames);
  const int resume_stage = resume_check();
  if (resume_stage != 0) {
    p = text;
    append_str(p, "pluck_error=resume");
    append_num(p, resume_stage);
    append_str(p, "\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  const int account_stage = accounting_check();
  if (account_stage != 0) {
    p = text;
    append_str(p, "pluck_error=account");
    append_num(p, account_stage);
    append_str(p, "\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  append_str(p, " pluck_resume_ok=1 pluck_account_ok=1");
  volatile char* tail = p;
  tail[0] = '\n';
  tail[1] = 0;
  semihost_write0(text);
  return 0;
}
