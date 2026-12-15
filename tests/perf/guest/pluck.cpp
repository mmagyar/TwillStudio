#include <cstddef>
#include <cstdint>
#include <new>

#include "../PluckTape.h"

#include "engine/Neon.h"
#include "engine/PluckBatch.h"
#include "perf/Counters.h"

extern "C" void semihost_write0(const char* text);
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
  int64_t gate;
  int quiet;
  bool retired;
};

alignas(16) unsigned char g_voice_storage[8][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_resume_storage[2][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_account_storage[4][2][sizeof(PlaitsVoice)];
alignas(16) unsigned char g_reject_storage[2][sizeof(PlaitsVoice)];
PlaitsVoice* g_voices[8] = {};
PluckSpan g_spans[kPluckMaxSpans];
uint32_t g_span_count = 0;
long long g_frames[3] = {};
bool g_overflow = false;
alignas(16) float g_output[2 * kPluckMaxFrames];

template <bool Quantize>
__attribute__((always_inline)) inline void pan_samples(const float* mono, float gl, float gr, float* left,
                                                       float* right, float& peak) {
  twill::neon::pan<true, Quantize>(mono, mono, gl, gr, left, right, 12, peak);
}

__attribute__((noinline, section(".perf_kernel"))) void kernel_region() {
  State states[8];
  for (int i = 0; i < 8; ++i) {
    states[i].started = ~0ull;
    states[i].gate = 0;
    states[i].quiet = 0;
    states[i].retired = false;
  }
  int out_pos = 0;
  bool overflow = false;
  for (uint32_t s = 0; s < g_span_count; ++s) {
    const PluckSpan& e = g_spans[s];
    PlaitsVoice& v = *g_voices[e.job];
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
      v.note_on();
      st.started = e.started;
      st.retired = false;
    }
    if (e.section == 1) st.retired = false;
    st.gate = e.gate;
    st.quiet = e.quiet;
    if (st.retired) continue;
    PluckSpanBatch batch;
    float main[12];
    batch.render_span(v, p, e.engine, st, 0, e.size, e.n, e.clock, main,
                      [&](int, uint64_t grid_clock, const PluckGridBatch::Input&, const float* mono) {
      if (out_pos + 12 > static_cast<int>(kPluckMaxFrames)) {
        overflow = true;
        return false;
      }
      const bool grouped = mono != main;
      float peak = 0;
      float outl[12], outr[12];
      if (grouped)
        pan_samples<true>(mono, e.gl, e.gr, outl, outr, peak);
      else
        pan_samples<false>(mono, e.gl, e.gr, outl, outr, peak);
      for (int i = 0; i < 12; ++i) {
        g_output[2 * (out_pos + i)] = outl[i];
        g_output[2 * (out_pos + i) + 1] = outr[i];
      }
      out_pos += 12;
      g_frames[e.section] += 12;
      if (st.gate > 0) {
        st.gate -= e.n;
        if (st.gate <= 0) v.note_off();
      } else {
        st.quiet = peak < twill::kQuietLevel ? st.quiet + 1 : 0;
        if (st.quiet > twill::kQuietBlocksToFree || grid_clock - st.started > twill::kMaxRingSamples)
          st.retired = true;
      }
      return !st.retired;
    });
    if (overflow) break;
  }
  g_overflow = overflow;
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

uint64_t hash_section(uint64_t hash, uint32_t frame_offset, long long frames) {
  const unsigned char* bytes = reinterpret_cast<const unsigned char*>(g_output + 2 * frame_offset);
  const unsigned long long count = static_cast<unsigned long long>(frames) * 2ull * sizeof(float);
  for (unsigned long long i = 0; i < count; ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

uint64_t hash_block(uint64_t hash, const float* samples) {
  const unsigned char* bytes = reinterpret_cast<const unsigned char*>(samples);
  for (unsigned long long i = 0; i < 12ull * sizeof(float); ++i) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

uint64_t hash_output(uint64_t hash, const float* main, const float* mono) {
  if (mono == main) return hash_block(hash, mono);
  float quantized[12];
  for (int i = 0; i < 12; ++i) {
    int v = 1 + static_cast<int>(mono[i] * -32767.0f);
    if (v < -32768) v = -32768;
    if (v > 32767) v = 32767;
    quantized[i] = static_cast<float>(v) * (1.0f / 32768.0f);
  }
  return hash_block(hash, quantized);
}

uint64_t constant_hash(int blocks, float value) {
  const uint64_t basis = 1469598103934665603ull;
  float values[12];
  for (int i = 0; i < 12; ++i) values[i] = value;
  uint64_t hash = basis;
  for (int i = 0; i < blocks; ++i) hash = hash_block(hash, values);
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
      first.quiet != 0 || first.clock != 1036 || first.started != 1000)
    return 2;
  if (!later.pluck || !later.repeat || later.remaining_grids != 11 || later.grid_samples != 12 || later.gate != 100000 ||
      later.quiet != 0 || later.clock != 1048 || later.started != 1000)
    return 3;
  const uint64_t basis = 1469598103934665603ull;
  bool inputs_ok = true;
  int resumed_callbacks = 0;
  auto run_span = [&](PluckSpanBatch& batch, PlaitsVoice& voice, State& state, int model, int start, int size,
                      uint64_t clock, uint64_t& hash, bool resumed) {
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
      if (input.gate != state.gate || input.quiet != state.quiet || input.started != state.started)
        inputs_ok = false;
      if (input.clock != grid_clock) inputs_ok = false;
      if (resumed && j == start && grid_clock != 1132) inputs_ok = false;
      hash = hash_output(hash, main, mono);
      return true;
    });
    if (grids != size - start) inputs_ok = false;
  };
  {
    uint64_t pre_a = basis, pre_b = basis;
    PluckSpanBatch pre_batch_a, pre_batch_b;
    run_span(pre_batch_a, *grouped_voice, grouped_state, 0, 0, 16, 1000, pre_a, false);
    run_span(pre_batch_b, *scalar_voice, scalar_state, 0, 0, 16, 1000, pre_b, false);
    if (!inputs_ok) return 4;
    if (pre_a != pre_b) return 5;
  }
  twill::perf::reset();
  const uint64_t grouped_before = twill::perf::read(twill::perf::kPluckGroupedGrids);
  const uint64_t scalar_before = twill::perf::read(twill::perf::kPluckScalarGrids);
  uint64_t grouped_hash = basis, scalar_hash = basis;
  inputs_ok = true;
  resumed_callbacks = 0;
  PluckSpanBatch grouped_batch, scalar_batch;
  run_span(grouped_batch, *grouped_voice, grouped_state, 19, 0, 8, 1000, grouped_hash, false);
  run_span(scalar_batch, *scalar_voice, scalar_state, 0, 0, 8, 1000, scalar_hash, false);
  run_span(grouped_batch, *grouped_voice, grouped_state, 19, 3, 15, 1096, grouped_hash, true);
  run_span(scalar_batch, *scalar_voice, scalar_state, 0, 3, 15, 1096, scalar_hash, false);
  if (!inputs_ok || resumed_callbacks != 12) return 6;
  if (is_silence(grouped_hash, 20) || is_silence(scalar_hash, 20)) return 7;
  if (grouped_hash != scalar_hash) return 8;
  if (twill::perf::read(twill::perf::kPluckGroupedGrids) - grouped_before != 20) return 9;
  if (twill::perf::read(twill::perf::kPluckScalarGrids) - scalar_before != 0) return 10;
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
        if (input.gate != state.gate || input.quiet != state.quiet || input.started != state.started)
          inputs_ok = false;
        if (input.clock != grid_clock) inputs_ok = false;
        hash = hash_output(hash, main, mono);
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
        if (input.gate != state.gate || input.quiet != state.quiet || input.started != state.started)
          inputs_ok = false;
        hash = hash_output(hash, main, mono);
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
  for (int i = 0; i < 8; ++i) {
    g_voices[i] = new (g_voice_storage[i]) PlaitsVoice();
    g_voices[i]->seed_random(0x21u + uint32_t(i) * 0x9E3779B9u);
  }
  twill::perf::reset();
  kernel_region();
  if (g_overflow) {
    append_str(p, "pluck_error=frames\n");
    *p = 0;
    semihost_write0(text);
    return 0;
  }
  const long long main_frames = g_frames[0];
  const long long cont_frames = g_frames[1];
  const long long edge_frames = g_frames[2];
  const uint64_t basis = 1469598103934665603ull;
  const uint64_t main_hash = hash_section(basis, 0, main_frames);
  const uint64_t cont_hash = hash_section(basis, static_cast<uint32_t>(main_frames), cont_frames);
  const uint64_t edge_hash = hash_section(basis, static_cast<uint32_t>(main_frames + cont_frames), edge_frames);
  const long long grouped = static_cast<long long>(twill::perf::read(twill::perf::kPluckGroupedGrids));
  const long long scalar = static_cast<long long>(twill::perf::read(twill::perf::kPluckScalarGrids));
  const long long attempts = static_cast<long long>(twill::perf::read(twill::perf::kPluckGroupAttempts));
  append_hash(p, "guest_digest=", main_hash);
  append_hash(p, " guest_continuation=", cont_hash);
  append_hash(p, " guest_edge=", edge_hash);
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
