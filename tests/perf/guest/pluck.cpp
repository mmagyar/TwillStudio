#include <cstddef>
#include <cstdint>
#include <new>

#include "../PluckTape.h"

#ifdef TWILL_VITA_NEON
#define private public
#include "engine/PlaitsVoice.h"
#undef private
#include "engine/Neon.h"
#endif

extern "C" void semihost_write0(const char* text);
extern "C" const unsigned char perf_pluck_start[];
extern "C" const unsigned char perf_pluck_end[];

namespace {

using twill::MacroParams;
using twill::PlaitsVoice;
using twill::perf_case::kPluckMaxFrames;
using twill::perf_case::kPluckMaxSpans;
using twill::perf_case::PluckSpan;
using twill::perf_case::read_pluck_span;

enum Reason {
  kWarmup = 0,
  kGate,
  kQuiet,
  kRing,
  kTail,
  kRetry,
  kUnsupported,
  kTrigger,
  kNoise,
  kUnprepared,
  kParams,
  kRatio,
  kNoiseAmount,
  kMoving,
  kShort,
  kReasonCount
};

struct State {
  unsigned long long started;
  long long gate;
  int quiet;
  bool retired;
};

struct Stats {
  long long grouped;
  long long scalar;
  long long attempts;
  long long reason[kReasonCount];
  long long frames[3];
};

alignas(16) unsigned char g_voice_storage[8][sizeof(PlaitsVoice)];
PlaitsVoice* g_voices[8] = {};
PluckSpan g_spans[kPluckMaxSpans];
uint32_t g_span_count = 0;
Stats g_stats = {};
alignas(16) float g_output[2 * kPluckMaxFrames];

__attribute__((always_inline)) inline int reject_reason_counter(int reason) {
  switch (reason) {
    case 1: return kTrigger;
    case 2: return kNoise;
    case 3: return kUnprepared;
    case 4: return kParams;
    case 5: return kRatio;
    case 6: return kNoiseAmount;
    case 7: return kMoving;
    case 8: return kShort;
    default: return kUnsupported;
  }
}

#ifdef TWILL_VITA_NEON
template <bool Quantize>
__attribute__((always_inline)) inline void pan_samples(const float* mono, float gl, float gr, float* left,
                                                       float* right, float& peak) {
  twill::neon::pan<true, Quantize>(mono, mono, gl, gr, left, right, 12, peak);
}
#endif

__attribute__((noinline, section(".perf_kernel"))) void kernel_region() {
#ifdef TWILL_VITA_NEON
  State states[8];
  for (int i = 0; i < 8; ++i) {
    states[i].started = ~0ull;
    states[i].gate = 0;
    states[i].quiet = 0;
    states[i].retired = false;
  }
  Stats stats = {};
  int out_pos = 0;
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
#ifdef TWILL_PLUCK_VARIABLE_BLOCKS
    constexpr int max_run = 8;
    float packed[max_run * 12];
    int buffered = 0;
    int run_blocks = 0;
    const bool attempt = e.engine == 19 && p.fm_amount == 0 && p.timbre_amount == 0 && p.morph_amount == 0;
#else
    constexpr int run = 8;
    float packed[run * 12];
    int buffered = 0;
    const bool can_group = e.engine == 19 && p.fm_amount == 0 && p.timbre_amount == 0 && p.morph_amount == 0;
    bool attempt = can_group;
#endif
    for (int j = 0; j < e.size; ++j) {
      if (st.retired) break;
      int scalar_reason = kUnsupported;
      const float* mono;
      float main[12];
      bool grouped = false;
#ifdef TWILL_PLUCK_VARIABLE_BLOCKS
      if (!buffered) {
        if (!attempt) {
          scalar_reason = kUnsupported;
        } else if (!v.strings_ready(p)) {
          scalar_reason = kWarmup;
        } else {
          int blocks = max_run < e.size - j ? max_run : e.size - j;
          int guard = 0;
          if (st.gate > 0) {
            while (blocks > 0 && st.gate <= static_cast<long long>(blocks) * e.n) --blocks;
            if (blocks == 0) guard = 1;
          }
          if (guard == 0) {
            const int quiet_room = 400 - st.quiet;
            if (quiet_room < blocks) {
              blocks = quiet_room;
              if (blocks <= 0) guard = 2;
            }
          }
          if (guard == 0) {
            while (blocks > 0 &&
                   static_cast<unsigned long long>(e.clock) +
                           static_cast<unsigned long long>((j + blocks) * e.n) - st.started >
                       480000ull)
              --blocks;
            if (blocks == 0) guard = 3;
          }
          if (blocks > 0) {
            ++stats.attempts;
            if (v.run_strings(packed, blocks)) {
              buffered = blocks;
              run_blocks = blocks;
            } else {
              scalar_reason = reject_reason_counter(v.string_reject_reason());
            }
          } else if (guard == 1) {
            scalar_reason = kGate;
          } else if (guard == 2) {
            scalar_reason = kQuiet;
          } else if (guard == 3) {
            scalar_reason = kRing;
          }
        }
      }
      if (buffered) {
        mono = packed + (run_blocks - buffered) * 12;
        --buffered;
        grouped = true;
        ++stats.grouped;
      } else {
        v.render_span(p, main, nullptr, j != 0);
        mono = main;
        ++stats.scalar;
        ++stats.reason[scalar_reason];
      }
#else
      if (!buffered) {
        if (!can_group) {
          scalar_reason = kUnsupported;
        } else if (!attempt) {
          scalar_reason = kRetry;
        } else if (j < 7) {
          scalar_reason = kWarmup;
        } else if (j + run > e.size) {
          scalar_reason = kTail;
        } else if (!(st.gate <= 0 || st.gate > static_cast<long long>(run) * e.n)) {
          scalar_reason = kGate;
        } else if (!(st.quiet <= 400 - run)) {
          scalar_reason = kQuiet;
        } else if (!(static_cast<unsigned long long>(e.clock) +
                         static_cast<unsigned long long>((j + run) * e.n) - st.started <=
                     480000ull)) {
          scalar_reason = kRing;
        } else {
          ++stats.attempts;
          if (v.run_strings(packed)) {
            buffered = run;
          } else {
            attempt = false;
            scalar_reason = kNoise;
          }
        }
      }
      if (buffered) {
        mono = packed + (run - buffered) * 12;
        --buffered;
        grouped = true;
        ++stats.grouped;
      } else {
        v.render_span(p, main, nullptr, j != 0);
        mono = main;
        ++stats.scalar;
        ++stats.reason[scalar_reason];
      }
#endif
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
      stats.frames[e.section] += 12;
      if (st.gate > 0) {
        st.gate -= e.n;
        if (st.gate <= 0) v.note_off();
      } else {
        st.quiet = peak < 1e-4f ? st.quiet + 1 : 0;
        const unsigned long long voice_clock =
            static_cast<unsigned long long>(e.clock) + static_cast<unsigned long long>(j * e.n);
        if (st.quiet > 400 || voice_clock - st.started > 480000ull) st.retired = true;
      }
    }
  }
  g_stats = stats;
#endif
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

const char* const kReasonNames[kReasonCount] = {
    "pluck_fallback_warmup=",     "pluck_fallback_gate=",       "pluck_fallback_quiet=",
    "pluck_fallback_ring=",       "pluck_fallback_tail=",       "pluck_fallback_retry=",
    "pluck_fallback_unsupported=", "pluck_fallback_trigger=",   "pluck_fallback_noise=",
    "pluck_fallback_unprepared=", "pluck_fallback_params=",     "pluck_fallback_ratio=",
    "pluck_fallback_noise_amount=", "pluck_fallback_moving=",   "pluck_fallback_short=",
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
  kernel_region();
  const long long main_frames = g_stats.frames[0];
  const long long cont_frames = g_stats.frames[1];
  const long long edge_frames = g_stats.frames[2];
  const uint64_t basis = 1469598103934665603ull;
  const uint64_t main_hash = hash_section(basis, 0, main_frames);
  const uint64_t cont_hash = hash_section(basis, static_cast<uint32_t>(main_frames), cont_frames);
  const uint64_t edge_hash =
      hash_section(basis, static_cast<uint32_t>(main_frames + cont_frames), edge_frames);
  append_hash(p, "guest_digest=", main_hash);
  append_hash(p, " guest_continuation=", cont_hash);
  append_hash(p, " guest_edge=", edge_hash);
  append_kv(p, " pluck_grouped_grids=", g_stats.grouped);
  append_kv(p, " pluck_scalar_grids=", g_stats.scalar);
  append_kv(p, " pluck_grids=", g_stats.grouped + g_stats.scalar);
  append_kv(p, " pluck_group_attempts=", g_stats.attempts);
  for (int r = 0; r < kReasonCount; ++r) {
    *p++ = ' ';
    append_str(p, kReasonNames[r]);
    append_num(p, g_stats.reason[r]);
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
