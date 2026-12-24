#pragma once
#include <algorithm>
#include <cstdint>

#include "engine/PlaitsVoice.h"
#include "engine/VoiceDsp.h"
#include "perf/Counters.h"

namespace twill {

constexpr float kQuietLevel = 1e-4f;
constexpr int quiet_blocks_to_free(int sample_rate) { return sample_rate / 10 / PlaitsVoice::kBlockSize; }
constexpr uint64_t max_ring_samples(int sample_rate) { return uint64_t(sample_rate) * 10; }
constexpr int kQuietBlocksToFree = quiet_blocks_to_free(PlaitsVoice::kSampleRate);
constexpr uint64_t kMaxRingSamples = max_ring_samples(PlaitsVoice::kSampleRate);

class PluckGridBatch {
 public:
  struct Input {
    bool pluck;
    bool repeat;
    int remaining_grids;
    int grid_samples;
    int64_t gate;
    int quiet;
    uint64_t clock;
    uint64_t released;
    bool gated = false;
    ToneStage* tone = nullptr;
  };

#if defined(__GNUC__)
  __attribute__((always_inline))
#endif
  inline const float* render(PlaitsVoice& synth, const MacroParams& params, float* scalar_out, const Input& in) {
#ifdef TWILL_VITA_NEON
    const bool supported = (in.gated || (in.pluck && params.harmonics > 0.26f)) && params.fm_amount == 0 &&
                           params.timbre_amount == 0 && params.morph_amount == 0;
    int scalar_reason = -1;
    if (!buffered_ && (in.pluck || in.gated)) {
      if (!supported) {
        latched_reason_ = -1;
        scalar_reason = perf::kPluckFallbackUnsupported;
      } else if (!synth.strings_ready(params)) {
        latched_reason_ = -1;
        scalar_reason = perf::kPluckFallbackWarmup;
      } else {
        int blocks = std::min(PlaitsVoice::kStringBlocks, in.remaining_grids);
        int guard = 0;
        if (in.gate > 0) {
          while (blocks > 0 && in.gate <= int64_t(blocks) * in.grid_samples) --blocks;
          if (blocks == 0) guard = 1;
        }
        if (guard == 0) {
          const int quiet_room = quiet_blocks_to_free(synth.sample_rate()) + 1 - in.quiet;
          if (quiet_room < blocks) {
            blocks = quiet_room;
            if (blocks <= 0) guard = 2;
          }
        }
        if (guard == 0 && in.gate <= 0) {
          while (blocks > 0 &&
                 in.clock + uint64_t(blocks) * uint64_t(in.grid_samples) - in.released >
                     max_ring_samples(synth.sample_rate()))
            --blocks;
          if (blocks == 0) guard = 3;
        }
        if (blocks > 0) {
          if (latched_reason_ >= 0) {
            scalar_reason = reject_counter(latched_reason_);
          } else {
            if (in.pluck) perf::add(perf::kPluckGroupAttempts);
            if (synth.run_strings(packed_, blocks)) {
              buffered_ = blocks;
              run_blocks_ = blocks;
              finish(in, blocks * PlaitsVoice::kBlockSize);
            } else if (in.pluck) {
              const int reason = synth.string_reject_reason();
              scalar_reason = reject_counter(reason);
              if (reason == 5 || reason == 6 || reason == 8) latched_reason_ = reason;
            }
          }
        } else if (guard == 1) {
          scalar_reason = perf::kPluckFallbackGate;
        } else if (guard == 2) {
          scalar_reason = perf::kPluckFallbackQuiet;
        } else if (guard == 3) {
          scalar_reason = perf::kPluckFallbackRing;
        }
      }
    }
    if (buffered_) {
      const float* mono = packed_ + (run_blocks_ - buffered_) * PlaitsVoice::kBlockSize;
      --buffered_;
      if (in.pluck) perf::add(perf::kPluckGroupedGrids);
      return mono;
    }
    synth.render_span(params, scalar_out, in.repeat);
    if (in.pluck) {
      perf::add(perf::kPluckScalarGrids);
      perf::add(scalar_reason >= 0 ? perf::Counter(scalar_reason) : perf::kPluckFallbackUnsupported);
    }
    return scalar_out;
#else
    (void)in;
    synth.render_span(params, scalar_out, in.repeat);
    return scalar_out;
#endif
  }

  static inline void record_scalar_unsupported() {
    perf::add(perf::kPluckScalarGrids);
    perf::add(perf::kPluckFallbackUnsupported);
  }

 private:
  static inline perf::Counter reject_counter(int reason) {
    switch (reason) {
      case 1: return perf::kPluckFallbackTrigger;
      case 2: return perf::kPluckFallbackNoise;
      case 3: return perf::kPluckFallbackUnprepared;
      case 4: return perf::kPluckFallbackParams;
      case 5: return perf::kPluckFallbackRatio;
      case 6: return perf::kPluckFallbackNoiseAmount;
      case 7: return perf::kPluckFallbackMoving;
      case 8: return perf::kPluckFallbackShort;
      default: return perf::kPluckFallbackUnsupported;
    }
  }

#ifdef TWILL_VITA_NEON
  void finish(const Input& in, int size) {
    if (in.pluck) {
      const float32x4_t scale = vdupq_n_f32(-32767.0f / 32768.0f), one = vdupq_n_f32(1.0f);
      for (int i = 0; i < size; i += 4) {
        const float32x4_t x = vmulq_f32(vld1q_f32(packed_ + i), scale);
        vst1q_f32(packed_ + i, vmaxq_f32(vminq_f32(x, one), vnegq_f32(one)));
      }
    }
    if (in.tone && in.tone->active()) in.tone->process_mono(packed_, size);
  }

  float packed_[PlaitsVoice::kStringBlocks * PlaitsVoice::kBlockSize];
  int buffered_ = 0;
  int run_blocks_ = 0;
  int latched_reason_ = -1;
#endif
};

class PluckSpanBatch {
 public:
#if defined(__GNUC__)
  __attribute__((always_inline))
#endif
  static inline uint64_t grid_clock(uint64_t clock, int j, int grid_samples) {
    return clock + uint64_t(j) * uint64_t(grid_samples);
  }

  template <typename VoiceState>
#if defined(__GNUC__)
  __attribute__((always_inline))
#endif
  static inline PluckGridBatch::Input make_input(bool pluck, const VoiceState& voice, int start, int j,
                                          int batch_size, int grid_samples, uint64_t grid_clock,
                                          int repeat_origin = -1) {
    const int origin = repeat_origin < 0 ? start : repeat_origin;
    return PluckGridBatch::Input{pluck, j != origin, batch_size - j, grid_samples, voice.gate, voice.quiet,
                                 grid_clock, voice.released};
  }

  template <typename VoiceState, typename GridFn>
#if defined(__GNUC__)
  __attribute__((always_inline))
#endif
  inline void render_span_ranged(PlaitsVoice& synth, const MacroParams& params, int model,
                                 const VoiceState& voice, int start, int end, int grid_samples,
                                 uint64_t clock, float* scalar_out, int repeat_origin, GridFn&& on_grid,
                                 ToneStage* tone = nullptr) {
    const bool pluck = model == 19;
    for (int j = start; j < end; ++j) {
      const uint64_t voice_clock = grid_clock(clock, j, grid_samples);
      PluckGridBatch::Input input =
          make_input(pluck, voice, start, j, end, grid_samples, voice_clock, repeat_origin);
      input.gated = model == 6 || model == 8;
      input.tone = tone;
      const float* mono = batch_.render(synth, params, scalar_out, input);
      if (!on_grid(j, voice_clock, input, mono)) return;
    }
  }

  template <typename VoiceState, typename GridFn>
#if defined(__GNUC__)
  __attribute__((always_inline))
#endif
  inline void render_span(PlaitsVoice& synth, const MacroParams& params, int model, const VoiceState& voice,
                          int start, int batch_size, int grid_samples, uint64_t clock, float* scalar_out,
                          GridFn&& on_grid) {
    render_span_ranged(synth, params, model, voice, start, batch_size, grid_samples, clock, scalar_out,
                       start, std::forward<GridFn>(on_grid));
  }

 private:
  PluckGridBatch batch_;
};

}
