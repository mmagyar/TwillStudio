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
    PluckSpanBatch batch;
    for (int j = 0; j < e.size; ++j) {
      if (st.retired) break;
      if (out_pos + 12 > static_cast<int>(kPluckMaxFrames)) {
        overflow = true;
        break;
      }
      float main[12];
      const uint64_t grid_clock = PluckSpanBatch::grid_clock(e.clock, j, e.n);
      const float* mono = batch.render(v, p, main, e.engine == 19, st, 0, j, e.size, e.n, grid_clock);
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
    }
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
  volatile char* tail = p;
  tail[0] = '\n';
  tail[1] = 0;
  semihost_write0(text);
  return 0;
}
