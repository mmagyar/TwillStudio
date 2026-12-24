// Copyright 2016 Emilie Gillet.
//
// Author: Emilie Gillet (emilie.o.gillet@gmail.com)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
// 
// See http://creativecommons.org/licenses/MIT/ for more information.
//
// -----------------------------------------------------------------------------
//
// A mixture of 7 sawtooth and square waveforms in the style of divide-down
// organs:
//
// [0]     [1]        [2]     [3]        [4]     [5]        [6]
// Saw 8', Square 8', Saw 4', Square 4', Saw 2', Square 2', Saw 1'
//
// Internally, this renders 4 band-limited sawtooths, from 8' to 1' from a
// single phase counter. The square waveforms are obtained by algebraic
// manipulations on the sawtooths, using the identity:
// Square 16' = 2 Sawtooth 16' - Sawtooth 8'

#ifndef PLAITS_DSP_OSCILLATOR_STRING_SYNTH_OSCILLATOR_H_
#define PLAITS_DSP_OSCILLATOR_STRING_SYNTH_OSCILLATOR_H_

#include <algorithm>
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#include <cstring>
#include <type_traits>
#endif

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/dsp/polyblep.h"
#ifdef TWILL_PERF_COUNTERS
#include "perf/Counters.h"
#endif

namespace plaits {

class StringSynthOscillator {
 public:
  StringSynthOscillator() { }
  ~StringSynthOscillator() { }
  
  inline void Init() {
    phase_ = 0.0f;
    next_sample_ = 0.0f;
    segment_ = 0.0f;
    
    frequency_ = 0.001f;
    saw_8_gain_ = 0.0f;
    saw_4_gain_ = 0.0f;
    saw_2_gain_ = 0.0f;
    saw_1_gain_ = 0.0f;
  }
  
#ifdef TWILL_VITA_NEON
  struct FourVoices {
    float32x4_t target_frequency, target_gains;
    float32x4_t phase, next, value[5];
    int32x4_t segment;
    size_t size = 0;
  };

  void Load(const FourVoices& state, int i) {
    phase_ = state.phase[i];
    next_sample_ = state.next[i];
    segment_ = state.segment[i];
    frequency_ = state.value[0][i];
    saw_8_gain_ = state.value[1][i];
    saw_4_gain_ = state.value[2][i];
    saw_2_gain_ = state.value[3][i];
    saw_1_gain_ = state.value[4][i];
  }

  void Store(FourVoices& state, int i) const {
    state.phase[i] = phase_;
    state.next[i] = next_sample_;
    state.segment[i] = segment_;
    state.value[0][i] = frequency_;
    state.value[1][i] = saw_8_gain_;
    state.value[2][i] = saw_4_gain_;
    state.value[3][i] = saw_2_gain_;
    state.value[4][i] = saw_1_gain_;
  }

  struct CorrectionResult {
    float32x4_t phase, current, next;
    int32x4_t segment;
  };
  __attribute__((noinline)) static CorrectionResult CorrectSettled(
      float32x4_t phase, float32x4_t current, float32x4_t next, int32x4_t upcoming, int32x4_t segment,
      float32x4_t frequency, float32x4_t gain8, float32x4_t gain4, float32x4_t gain2, float32x4_t gain1) {
    auto correct = [&](int k) {
      if (upcoming[k] == segment[k]) return;
      float jump = 0;
      if (upcoming[k] == 8) {
        phase[k] -= 8;
        upcoming[k] = 0;
        jump -= gain8[k];
      }
      if (!(upcoming[k] & 3)) jump -= gain4[k];
      if (!(upcoming[k] & 1)) jump -= gain2[k];
      jump -= gain1[k];
      if (jump != 0) {
        float t = (phase[k] - float(upcoming[k])) / frequency[k];
        current[k] += stmlib::ThisBlepSample(t) * jump;
        next[k] += stmlib::NextBlepSample(t) * jump;
      }
    };
    correct(0);
    correct(1);
    correct(2);
    correct(3);
    return {phase, current, next, upcoming};
  }
  struct SettledResult {
    float32x4_t phase, next;
    int32x4_t segment;
  };
  __attribute__((noinline)) static SettledResult RenderSettled(
      float32x4_t phase, float32x4_t next, int32x4_t segment,
      float32x4_t frequency, float32x4_t gain8, float32x4_t gain4,
      float32x4_t gain2, float32x4_t gain1,
      float* out, float* aux, size_t size) {
    float32x4_t half, quarter, eighth;
    auto update_offsets = [&] {
      half = vaddq_f32(vcvtq_f32_s32(vandq_s32(segment, vdupq_n_s32(4))), vdupq_n_f32(2.0f));
      quarter = vaddq_f32(vcvtq_f32_s32(vandq_s32(segment, vdupq_n_s32(6))), vdupq_n_f32(1.0f));
      eighth = vaddq_f32(vcvtq_f32_s32(segment), vdupq_n_f32(0.5f));
    };
    update_offsets();
    for (size_t j = 0; j < size; ++j) {
      auto current = next;
      next = vdupq_n_f32(0);
      phase = vaddq_f32(phase, frequency);
      auto upcoming = vcvtq_s32_f32(phase);
      auto mask = vceqq_s32(upcoming, segment);
      auto pairmask = vand_u32(vget_low_u32(mask), vget_high_u32(mask));
      if (vget_lane_u32(vpmin_u32(pairmask, pairmask), 0) == 0) {
        auto result = CorrectSettled(phase, current, next, upcoming, segment, frequency,
                                     gain8, gain4, gain2, gain1);
        phase = result.phase;
        current = result.current;
        next = result.next;
        segment = result.segment;
        update_offsets();
      }
      auto saw = [&](float32x4_t offset, float32x4_t gain) {
        return vmulq_f32(vsubq_f32(phase, offset), gain);
      };
      next = vmlaq_f32(next, saw(vdupq_n_f32(4.0f), gain8), vdupq_n_f32(0.125f));
      next = vmlaq_f32(next, saw(half, gain4), vdupq_n_f32(0.25f));
      next = vmlaq_f32(next, saw(quarter, gain2), vdupq_n_f32(0.5f));
      next = vaddq_f32(next, saw(eighth, gain1));
      auto doubled = vaddq_f32(current, current);
      auto pair = vadd_f32(vdup_n_f32(0), vget_low_f32(doubled));
      pair = vadd_f32(pair, vget_high_f32(doubled));
      out[j] = pair[0];
      aux[j] = pair[1];
    }
    return {phase, next, segment};
  }

  static constexpr int kLongestRun = 96;

  static bool All(uint32x4_t mask) {
    const uint32x2_t pair = vand_u32(vget_low_u32(mask), vget_high_u32(mask));
    return vget_lane_u32(vpmin_u32(pair, pair), 0) != 0;
  }

  static float32x4_t MixGains(const float* reg) {
    const float32x4_t registration = {
        reg[0] + 2.0f * reg[1],
        reg[2] - reg[1] + 2.0f * reg[3],
        reg[4] - reg[3] + 2.0f * reg[5],
        reg[6] - reg[5]};
    return vmulq_n_f32(registration, 0.25f);
  }

  static bool Settled(const float* freq, const float* reg, const FourVoices& cache) {
    const float32x4_t frequencies = vmulq_n_f32(vld1q_f32(freq), 8.0f);
    return cache.size != 0 && All(vandq_u32(vandq_u32(vceqq_f32(frequencies, cache.target_frequency),
                                                      vceqq_f32(MixGains(reg), cache.target_gains)),
                                            vcgtq_f32(frequencies, vdupq_n_f32(1.0e-5f))));
  }

  __attribute__((noinline)) static void FindPhases(FourVoices& s, float32x4_t inverse, float (*phases)[4], int size) {
    const float32x4_t step = s.value[0], end = vdupq_n_f32(8.0f), margin = vdupq_n_f32(2.0f);
    float32x4_t phase = s.phase;
    for (int n = 0; n < size;) {
      const float32x4_t room = vsubq_f32(vmulq_f32(vsubq_f32(end, phase), inverse), margin);
      const float32x2_t least = vpmin_f32(vget_low_f32(room), vget_high_f32(room));
      const int32x2_t whole = vcvt_s32_f32(vpmin_f32(least, least));
      const int sure = std::min(size - n, std::max(0, static_cast<int>(vget_lane_s32(whole, 0))));
      for (const int stop = n + sure; n < stop; ++n) {
        phase = vaddq_f32(phase, step);
        vst1q_f32(phases[n], phase);
      }
      if (n == size) break;
      phase = vaddq_f32(phase, step);
      const uint32x4_t wraps = vcgeq_f32(phase, end);
      phase = vsubq_f32(phase, vreinterpretq_f32_u32(vandq_u32(wraps, vreinterpretq_u32_f32(end))));
      vst1q_f32(phases[n++], phase);
    }
    s.phase = phase;
  }

  __attribute__((noinline)) static void RenderRamps(FourVoices& s, float (*pair)[2], int size) {
    struct Edge {
      int frame, channel;
      float current, next;
    };
    alignas(16) float phases[kLongestRun][4], start[4], inverse[4], level[8][4], jump[8][4];
    alignas(16) float stairs[kLongestRun][2] = {};
    alignas(16) int32_t segments[4];
    const float32x4_t two = vdupq_n_f32(2.0f), eight = vaddq_f32(s.value[1], s.value[1]);
    const float32x4_t four = vaddq_f32(s.value[2], s.value[2]), half = vaddq_f32(s.value[3], s.value[3]);
    const float32x4_t whole = vaddq_f32(s.value[4], s.value[4]);
    for (int k = 0; k < 8; ++k) {
      float32x4_t offset = vmulq_n_f32(eight, -0.5f);
      offset = vsubq_f32(offset, vmulq_n_f32(four, 0.25f * static_cast<float>((k & 4) + 2)));
      offset = vsubq_f32(offset, vmulq_n_f32(half, 0.5f * static_cast<float>((k & 6) + 1)));
      vst1q_f32(level[k], vsubq_f32(offset, vmulq_n_f32(whole, static_cast<float>(k) + 0.5f)));
      float32x4_t drop = whole;
      if (!(k & 1)) drop = vaddq_f32(drop, half);
      if (!(k & 3)) drop = vaddq_f32(drop, four);
      if (!k) drop = vaddq_f32(drop, eight);
      vst1q_f32(jump[k], vnegq_f32(drop));
    }
    float32x4_t slope = vaddq_f32(whole, vmulq_n_f32(half, 0.5f));
    slope = vaddq_f32(slope, vaddq_f32(vmulq_n_f32(four, 0.25f), vmulq_n_f32(eight, 0.125f)));
    float32x4_t over = vrecpeq_f32(s.value[0]);
    over = vmulq_f32(over, vrecpsq_f32(s.value[0], over));
    over = vmulq_f32(over, vrecpsq_f32(s.value[0], over));
    vst1q_f32(inverse, over);
    vst1q_f32(start, s.phase);
    vst1q_s32(segments, s.segment);
    FindPhases(s, over, phases, size);

    Edge edges[4 * kLongestRun];
    int count = 0;
    for (int k = 0; k < 4; ++k) {
      static constexpr int32_t kWholeBits[9] = {0,          0x3f800000, 0x40000000, 0x40400000, 0x40800000,
                                                0x40a00000, 0x40c00000, 0x40e00000, 0x41000000};
      const int channel = k & 1;
      const auto bits = [&](int n) {
        int32_t value;
        std::memcpy(&value, &phases[n][k], sizeof value);
        return value;
      };
      int segment = segments[k], at = -1;
      float from = start[k];
      stairs[0][channel] += level[segment][k];
      for (;;) {
        const auto crossed = [&](int n) {
          return segment == 7 ? bits(n) < kWholeBits[7] : bits(n) >= kWholeBits[segment + 1];
        };
        int n = at + static_cast<int>((static_cast<float>(segment + 1) - from) * inverse[k]);
        n = std::max(n, at + 1);
        while (n < size && !crossed(n)) ++n;
        if (n > size) n = size;
        while (n > at + 1 && crossed(n - 1)) --n;
        if (n >= size) break;
        const int upcoming = (segment + 1) & 7;
        from = phases[n][k];
        const float t = (from - static_cast<float>(upcoming)) * inverse[k];
        edges[count++] = {n, channel, stmlib::ThisBlepSample(t) * jump[upcoming][k],
                          stmlib::NextBlepSample(t) * jump[upcoming][k]};
        stairs[n][channel] += level[upcoming][k] - level[segment][k];
        segment = upcoming;
        at = n;
      }
      segments[k] = segment;
    }
    s.segment = vld1q_s32(segments);

    float32x2_t next = vmul_f32(vadd_f32(vget_low_f32(s.next), vget_high_f32(s.next)), vget_low_f32(two));
    float32x2_t stair = vdup_n_f32(0.0f);
#pragma GCC unroll 4
    for (int n = 0; n < size; ++n) {
      const float32x4_t scaled = vmulq_f32(vld1q_f32(phases[n]), slope);
      stair = vadd_f32(stair, vld1_f32(stairs[n]));
      vst1_f32(pair[n], next);
      next = vadd_f32(vadd_f32(vget_low_f32(scaled), vget_high_f32(scaled)), stair);
    }
    float last[2];
    vst1_f32(last, next);
    for (int i = 0; i < count; ++i) {
      const Edge& e = edges[i];
      pair[e.frame][e.channel] += e.current;
      (e.frame + 1 < size ? pair[e.frame + 1] : last)[e.channel] += e.next;
    }
    s.next = vcombine_f32(vmul_n_f32(vld1_f32(last), 0.5f), vdup_n_f32(0.0f));
#ifdef TWILL_PERF_COUNTERS
    twill::perf::add(twill::perf::kVectorPadFrames, uint64_t(size));
#endif
  }

  __attribute__((noinline)) static bool RenderFour(const float* freq, const float* reg, float* out, float* aux,
                         size_t size, FourVoices& cache) {
    auto all = [](uint32x4_t mask) {
      auto pair = vand_u32(vget_low_u32(mask), vget_high_u32(mask));
      return vget_lane_u32(vpmin_u32(pair, pair), 0) != 0;
    };
    const auto frequencies = vmulq_n_f32(vld1q_f32(freq), 8.0f);
    if (!all(vcleq_f32(frequencies, vdupq_n_f32(0.5f)))) {
      cache.size = 0;
      return false;
    }
    auto phase = cache.phase;
    auto next = cache.next;
    auto segment = cache.segment;
    auto frequency = cache.value[0];
    auto gain8 = cache.value[1];
    auto gain4 = cache.value[2];
    auto gain2 = cache.value[3];
    auto gain1 = cache.value[4];
    const auto gains = MixGains(reg);
    const bool settled = cache.size == size &&
        all(vandq_u32(vceqq_f32(frequencies, cache.target_frequency),
                      vceqq_f32(gains, cache.target_gains)));
    float32x4_t step[5];
    if (!settled) {
      cache.target_frequency = frequencies;
      cache.target_gains = gains;
      step[0] = frequencies;
      for (int i = 0; i < 4; ++i) step[i + 1] = vdupq_n_f32(gains[i]);
      auto unchanged = vdupq_n_u32(UINT32_MAX);
      for (int i = 0; i < 5; ++i) {
        auto value = cache.value[i];
        auto delta = vsubq_f32(step[i], value);
        step[i] = delta / float(size);
        unchanged = vandq_u32(unchanged, vceqq_f32(vaddq_f32(value, step[i]), value));
      }
      cache.size = all(unchanged) ? size : 0;
    }
    float32x4_t half, quarter, eighth;
    auto update_offsets = [&] {
      half = vaddq_f32(vcvtq_f32_s32(vandq_s32(segment, vdupq_n_s32(4))), vdupq_n_f32(2.0f));
      quarter = vaddq_f32(vcvtq_f32_s32(vandq_s32(segment, vdupq_n_s32(6))), vdupq_n_f32(1.0f));
      eighth = vaddq_f32(vcvtq_f32_s32(segment), vdupq_n_f32(0.5f));
    };
    update_offsets();
    if (settled) {
      auto result = RenderSettled(phase, next, segment, frequency, gain8, gain4, gain2, gain1, out, aux, size);
      phase = result.phase;
      next = result.next;
      segment = result.segment;
    } else {
      for (size_t j = 0; j < size; ++j) {
        auto current = next;
        next = vdupq_n_f32(0);
        frequency = vaddq_f32(frequency, step[0]);
        gain8 = vaddq_f32(gain8, step[1]);
        gain4 = vaddq_f32(gain4, step[2]);
        gain2 = vaddq_f32(gain2, step[3]);
        gain1 = vaddq_f32(gain1, step[4]);
        phase = vaddq_f32(phase, frequency);
        auto upcoming = vcvtq_s32_f32(phase);
        if (!all(vceqq_s32(upcoming, segment))) {
          auto correct = [&](int k) {
            if (upcoming[k] == segment[k]) return;
            float jump = 0;
            if (upcoming[k] == 8) {
              phase[k] -= 8;
              upcoming[k] = 0;
              jump -= gain8[k];
            }
            if (!(upcoming[k] & 3)) jump -= gain4[k];
            if (!(upcoming[k] & 1)) jump -= gain2[k];
            jump -= gain1[k];
            if (jump != 0) {
              float t = (phase[k] - float(upcoming[k])) / frequency[k];
              current[k] += stmlib::ThisBlepSample(t) * jump;
              next[k] += stmlib::NextBlepSample(t) * jump;
            }
          };
          correct(0);
          correct(1);
          correct(2);
          correct(3);
          segment = upcoming;
          update_offsets();
        }
        auto saw = [&](float32x4_t offset, float32x4_t gain) {
          return vmulq_f32(vsubq_f32(phase, offset), gain);
        };
        next = vmlaq_f32(next, saw(vdupq_n_f32(4.0f), gain8), vdupq_n_f32(0.125f));
        next = vmlaq_f32(next, saw(half, gain4), vdupq_n_f32(0.25f));
        next = vmlaq_f32(next, saw(quarter, gain2), vdupq_n_f32(0.5f));
        next = vaddq_f32(next, saw(eighth, gain1));
        auto doubled = vaddq_f32(current, current);
        auto pair = vadd_f32(vdup_n_f32(0), vget_low_f32(doubled));
        pair = vadd_f32(pair, vget_high_f32(doubled));
        out[j] = pair[0];
        aux[j] = pair[1];
      }
    }
    cache.phase = phase;
    cache.next = next;
    cache.segment = segment;
    cache.value[0] = frequency;
    cache.value[1] = gain8;
    cache.value[2] = gain4;
    cache.value[3] = gain2;
    cache.value[4] = gain1;
#ifdef TWILL_PERF_COUNTERS
    twill::perf::add(twill::perf::kVectorPadFrames, size);
#endif
    return true;
  }

  bool Silent() const {
    const float32x4_t gains = {saw_8_gain_, saw_4_gain_, saw_2_gain_, saw_1_gain_};
    const uint32x4_t audible = vcagtq_f32(gains, vdupq_n_f32(1.0e-6f));
    const uint32x2_t pair = vorr_u32(vget_low_u32(audible), vget_high_u32(audible));
    return vget_lane_u32(vpmax_u32(pair, pair), 0) == 0;
  }

  void Skip(float frequency, size_t size) {
    frequency *= 8.0f;
    const float frames = static_cast<float>(size);
    phase_ += frames * frequency_ + 0.5f * (frames + 1.0f) * (frequency - frequency_);
    frequency_ = frequency;
    phase_ -= 8.0f * static_cast<float>(static_cast<int>(phase_ * 0.125f));
    segment_ = static_cast<int>(phase_);
    next_sample_ = 0.0f;
  }

  __attribute__((noinline)) static void AddFour(
      StringSynthOscillator* const* voices,
      const float* frequencies,
      const float* registration,
      const float* gains,
      float* out,
      size_t size) {
    alignas(16) float load[7][4];
    alignas(16) int32_t segments[4];
    for (int i = 0; i < 4; ++i) {
      const StringSynthOscillator& voice = *voices[i];
      load[0][i] = voice.frequency_;
      load[1][i] = voice.saw_8_gain_;
      load[2][i] = voice.saw_4_gain_;
      load[3][i] = voice.saw_2_gain_;
      load[4][i] = voice.saw_1_gain_;
      load[5][i] = voice.phase_;
      load[6][i] = voice.next_sample_;
      segments[i] = voice.segment_;
    }
    const float mix[4] = {
        registration[0] + 2.0f * registration[1],
        registration[2] - registration[1] + 2.0f * registration[3],
        registration[4] - registration[3] + 2.0f * registration[5],
        registration[6] - registration[5]};
    const float per_sample = 1.0f / static_cast<float>(size);
    const float32x4_t gain = vld1q_f32(gains);
    float32x4_t value[5], step[5];
    for (int i = 0; i < 5; ++i) {
      value[i] = vld1q_f32(load[i]);
      const float32x4_t target = i == 0
          ? vmulq_n_f32(vld1q_f32(frequencies), 8.0f)
          : vmulq_n_f32(gain, mix[i - 1]);
      step[i] = vmulq_n_f32(vsubq_f32(target, value[i]), per_sample);
    }
    float32x4_t frequency = value[0], gain8 = value[1], gain4 = value[2], gain2 = value[3], gain1 = value[4];
    float32x4_t phase = vld1q_f32(load[5]);
    float32x4_t next = vld1q_f32(load[6]);
    int32x4_t segment = vld1q_s32(segments);
    float32x4_t half, quarter, eighth;
    const auto update_offsets = [&] {
      half = vaddq_f32(vcvtq_f32_s32(vandq_s32(segment, vdupq_n_s32(4))), vdupq_n_f32(2.0f));
      quarter = vaddq_f32(vcvtq_f32_s32(vandq_s32(segment, vdupq_n_s32(6))), vdupq_n_f32(1.0f));
      eighth = vaddq_f32(vcvtq_f32_s32(segment), vdupq_n_f32(0.5f));
    };
    update_offsets();
    for (size_t j = 0; j < size; ++j) {
      float32x4_t current = next;
      next = vdupq_n_f32(0.0f);
      frequency = vaddq_f32(frequency, step[0]);
      gain8 = vaddq_f32(gain8, step[1]);
      gain4 = vaddq_f32(gain4, step[2]);
      gain2 = vaddq_f32(gain2, step[3]);
      gain1 = vaddq_f32(gain1, step[4]);
      phase = vaddq_f32(phase, frequency);
      const int32x4_t upcoming = vcvtq_s32_f32(phase);
      const uint32x4_t same = vceqq_s32(upcoming, segment);
      const uint32x2_t pair = vand_u32(vget_low_u32(same), vget_high_u32(same));
      if (vget_lane_u32(vpmin_u32(pair, pair), 0) == 0) {
        const CorrectionResult result = CorrectSettled(
            phase, current, next, upcoming, segment, frequency, gain8, gain4, gain2, gain1);
        phase = result.phase;
        current = result.current;
        next = result.next;
        segment = result.segment;
        update_offsets();
      }
      const auto saw = [&](float32x4_t offset, float32x4_t level) {
        return vmulq_f32(vsubq_f32(phase, offset), level);
      };
      next = vmlaq_n_f32(next, saw(vdupq_n_f32(4.0f), gain8), 0.125f);
      next = vmlaq_n_f32(next, saw(half, gain4), 0.25f);
      next = vmlaq_n_f32(next, saw(quarter, gain2), 0.5f);
      next = vaddq_f32(next, saw(eighth, gain1));
      float32x2_t sum = vadd_f32(vget_low_f32(current), vget_high_f32(current));
      sum = vpadd_f32(sum, sum);
      vst1_lane_f32(out + j, vadd_f32(vld1_dup_f32(out + j), vadd_f32(sum, sum)), 0);
    }
    vst1q_f32(load[0], frequency);
    vst1q_f32(load[1], gain8);
    vst1q_f32(load[2], gain4);
    vst1q_f32(load[3], gain2);
    vst1q_f32(load[4], gain1);
    vst1q_f32(load[5], phase);
    vst1q_f32(load[6], next);
    vst1q_s32(segments, segment);
    for (int i = 0; i < 4; ++i) {
      StringSynthOscillator& voice = *voices[i];
      voice.frequency_ = load[0][i];
      voice.saw_8_gain_ = load[1][i];
      voice.saw_4_gain_ = load[2][i];
      voice.saw_2_gain_ = load[3][i];
      voice.saw_1_gain_ = load[4][i];
      voice.phase_ = load[5][i];
      voice.next_sample_ = load[6][i];
      voice.segment_ = segments[i];
    }
  }
#endif

  inline void Render(
      float frequency,
      const float* unshifted_registration,
      float gain,
      float* out,
      size_t size) {
    frequency *= 8.0f;
    
    // Deal with very high frequencies by shifting everything 1 or 2 octave
    // down: Instead of playing the 1st harmonic of a 8kHz wave, we play the
    // second harmonic of a 4kHz wave.
    size_t shift = 0;
    while (frequency > 0.5f) {
      shift += 2;
      frequency *= 0.5f;
    }
    // Frequency is just too high.
    if (shift >= 8) {
      return;
    }
    
    float registration[7];
    std::fill(&registration[0], &registration[shift], 0.0f);
    std::copy(
        &unshifted_registration[0],
        &unshifted_registration[7 - shift],
        &registration[shift]);
    
    stmlib::ParameterInterpolator fm(&frequency_, frequency, size);
    stmlib::ParameterInterpolator saw_8_gain_modulation(
        &saw_8_gain_,
        (registration[0] + 2.0f * registration[1]) * gain,
        size);
    stmlib::ParameterInterpolator saw_4_gain_modulation(
        &saw_4_gain_,
        (registration[2] - registration[1] + 2.0f * registration[3]) * gain,
        size);
    stmlib::ParameterInterpolator saw_2_gain_modulation(
        &saw_2_gain_,
        (registration[4] - registration[3] + 2.0f * registration[5]) * gain,
        size);
    stmlib::ParameterInterpolator saw_1_gain_modulation(
        &saw_1_gain_,
        (registration[6] - registration[5]) * gain,
        size);
    
    float phase = phase_;
    float next_sample = next_sample_;
    int segment = segment_;
    while (size--) {
      float this_sample = next_sample;
      next_sample = 0.0f;
  
      const float frequency = fm.Next();
      const float saw_8_gain = saw_8_gain_modulation.Next();
      const float saw_4_gain = saw_4_gain_modulation.Next();
      const float saw_2_gain = saw_2_gain_modulation.Next();
      const float saw_1_gain = saw_1_gain_modulation.Next();

      phase += frequency;
      int next_segment = static_cast<int>(phase);
      if (next_segment != segment) {
        float discontinuity = 0.0f;
        if (next_segment == 8) {
          phase -= 8.0f;
          next_segment -= 8;
          discontinuity -= saw_8_gain;
        }
        if ((next_segment & 3) == 0) {
          discontinuity -= saw_4_gain;
        }
        if ((next_segment & 1) == 0) {
          discontinuity -= saw_2_gain;
        }
        discontinuity -= saw_1_gain;
        if (discontinuity != 0.0f) {
          float fraction = phase - static_cast<float>(next_segment);
          float t = fraction / frequency;
          this_sample += stmlib::ThisBlepSample(t) * discontinuity;
          next_sample += stmlib::NextBlepSample(t) * discontinuity;
        }
      }
      segment = next_segment;
      
      next_sample += (phase - 4.0f) * saw_8_gain * 0.125f;
      next_sample += (phase - float(segment & 4) - 2.0f) * saw_4_gain * 0.25f;
      next_sample += (phase - float(segment & 6) - 1.0f) * saw_2_gain * 0.5f;
      next_sample += (phase - float(segment & 7) - 0.5f) * saw_1_gain;
      *out++ += 2.0f * this_sample;
    }
    next_sample_ = next_sample;
    phase_ = phase;
    segment_ = segment;
  }
 
 private:
  // Oscillator state.
  float phase_;
  float next_sample_;
  int segment_;

  // For interpolation of parameters.
  float frequency_;
  float saw_8_gain_;
  float saw_4_gain_;
  float saw_2_gain_;
  float saw_1_gain_;

  DISALLOW_COPY_AND_ASSIGN(StringSynthOscillator);
};
  
}  // namespace plaits

#endif  // PLAITS_DSP_OSCILLATOR_STRING_SYNTH_OSCILLATOR_H_
