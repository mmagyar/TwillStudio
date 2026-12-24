// Copyright 2014 Emilie Gillet.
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
// Ensemble FX.

#ifndef PLAITS_DSP_FX_ENSEMBLE_H_
#define PLAITS_DSP_FX_ENSEMBLE_H_

#include "stmlib/stmlib.h"

#include "stmlib/dsp/dsp.h"

#include "plaits/dsp/dsp.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"
#include "plaits/dsp/fx/fx_engine.h"
#include "plaits/resources.h"

namespace plaits {

class Ensemble {
 public:
  typedef FxEngine<1024, FORMAT_32_BIT> E;
  
  Ensemble() { }
  ~Ensemble() { }
  
  void Init(E::T* buffer) {
    engine_.Init(buffer);
    phase_1_ = 0;
    phase_2_ = 0;
#ifdef TWILL_VITA_NEON
    std::fill_n(engine_.raw_buffer(), kBufferSize, 0.0f);
    ring_pos_ = 0;
#endif
  }
  
  void Reset() {
    engine_.Clear();
#ifdef TWILL_VITA_NEON
    std::fill_n(engine_.raw_buffer(), kBufferSize, 0.0f);
    ring_pos_ = 0;
#endif
  }
  
  void Process(float* left, float* right, size_t size) {
#ifdef TWILL_VITA_NEON
    float pair[kLongestRun][2];
    for (size_t i = 0; i < size; ++i) pair[i][0] = left[i], pair[i][1] = right[i];
    ProcessPair(pair, left, right, static_cast<int>(size));
#else
    typedef E::Reserve<511, E::Reserve<511> > Memory;
    E::DelayLine<Memory, 0> line_l;
    E::DelayLine<Memory, 1> line_r;
    E::Context c;

    while (size--) {
      engine_.Start(&c);
      float dry_amount = 1.0f - amount_ * 0.5f;
    
      // Update LFO.
      const uint32_t one_third = 1417339207UL;
      const uint32_t two_third = 2834678415UL;
      
      phase_1_ += kSlowIncrement; // 0.75 Hz
      phase_2_ += kFastIncrement; // 6.57 Hz
      float slow_0 = SineRaw(phase_1_);
      float slow_120 = SineRaw(phase_1_ + one_third);
      float slow_240 = SineRaw(phase_1_ + two_third);
      float fast_0 = SineRaw(phase_2_);
      float fast_120 = SineRaw(phase_2_ + one_third);
      float fast_240 = SineRaw(phase_2_ + two_third);
      
      // Max deviation: 176
      float a = depth_ * (160.0f * kRateRatio);
      float b = depth_ * (16.0f * kRateRatio);
      
      float mod_1 = slow_0 * a + fast_0 * b;
      float mod_2 = slow_120 * a + fast_120 * b;
      float mod_3 = slow_240 * a + fast_240 * b;
    
      float wet = 0.0f;
    
      // Sum L & R channel to send to chorus line.
      c.Read(*left, 1.0f);
      c.Write(line_l, 0.0f);
      c.Read(*right, 1.0f);
      c.Write(line_r, 0.0f);
    
      c.Interpolate(line_l, mod_1 + kCenter, 0.33f);
      c.Interpolate(line_l, mod_2 + kCenter, 0.33f);
      c.Interpolate(line_r, mod_3 + kCenter, 0.33f);
      c.Write(wet, 0.0f);
      *left = wet * amount_ + *left * dry_amount;
      
      c.Interpolate(line_r, mod_1 + kCenter, 0.33f);
      c.Interpolate(line_r, mod_2 + kCenter, 0.33f);
      c.Interpolate(line_l, mod_3 + kCenter, 0.33f);
      c.Write(wet, 0.0f);
      *right = wet * amount_ + *right * dry_amount;
      left++;
      right++;
    }
#endif
  }
#ifdef TWILL_VITA_NEON
  __attribute__((noinline)) void ProcessPair(const float (*pair)[2], float* left, float* right, int size) {
    static_assert(kRing >= int(kCenter + 176.0f * kRateRatio) + 2 + kLongestRun && kMirror > kLongestRun);
    float* const lines[2] = {engine_.raw_buffer(), engine_.raw_buffer() + kRing + kMirror};
    const float dry = 1.0f - amount_ * 0.5f;
    for (int n = 0; n < size; n += 4) {
      const float32x4x2_t in = vld2q_f32(pair[n]);
      const int at = (ring_pos_ + n) & (kRing - 1);
      vst1q_f32(lines[0] + at, in.val[0]);
      vst1q_f32(lines[1] + at, in.val[1]);
      if (at < kMirror) {
        vst1q_f32(lines[0] + at + kRing, in.val[0]);
        vst1q_f32(lines[1] + at + kRing, in.val[1]);
      }
      vst1q_f32(left + n, vmulq_n_f32(in.val[0], dry));
      if (right) vst1q_f32(right + n, vmulq_n_f32(in.val[1], dry));
    }
    const float a = depth_ * (160.0f * kRateRatio), b = depth_ * (16.0f * kRateRatio), wet = 0.33f * amount_;
    constexpr uint32_t kShift = 32 - kSineLUTBits, kPart = (1u << kShift) - 1;
    for (int tap = 0; tap < 3; ++tap) {
      const uint32_t turn = tap == 0 ? 0u : tap == 1 ? 1417339207u : 2834678415u;
      uint32_t slow = phase_1_ + turn + kSlowIncrement, fast = phase_2_ + turn + kFastIncrement;
      const float* const first = lines[tap == 2], *const second = lines[tap != 2];
      for (int n = 0; n < size;) {
        const float offset = (lut_sine[slow >> kShift] * a + lut_sine[fast >> kShift] * b) + kCenter;
        const int delay = static_cast<int>(offset);
        const float older = (offset - static_cast<float>(delay)) * wet;
        const uint32_t held = std::min((kPart - (slow & kPart)) / kSlowIncrement, (kPart - (fast & kPart)) / kFastIncrement);
        const int count = std::min(size - n, static_cast<int>(held) + 1);
        const int at = (ring_pos_ + n - delay - 1) & (kRing - 1);
        AddTap(left + n, first + at, older, wet - older, count);
        if (right) AddTap(right + n, second + at, older, wet - older, count);
        n += count;
        slow += static_cast<uint32_t>(count) * kSlowIncrement;
        fast += static_cast<uint32_t>(count) * kFastIncrement;
      }
    }
    phase_1_ += static_cast<uint32_t>(size) * kSlowIncrement;
    phase_2_ += static_cast<uint32_t>(size) * kFastIncrement;
    ring_pos_ = (ring_pos_ + size) & (kRing - 1);
  }
  static constexpr int kLongestRun = 96;
  static constexpr int kRing = 512, kMirror = 128;
  static constexpr size_t kBufferSize = 2 * (kRing + kMirror);
#else
  static constexpr size_t kBufferSize = 1024;
#endif
  inline void set_amount(float amount) {
    amount_ = amount;
  }
  
  inline void set_depth(float depth) {
    depth_ = depth;
  }
  
 private:
#ifdef TWILL_VITA_NEON
  static inline void AddTap(float* out, const float* line, float older, float newer, int count) {
    const float32x2_t weights = {older, newer};
    int i = 0;
    for (; i + 4 <= count; i += 4) {
      const float32x4_t a = Apart(vmulq_lane_f32(vld1q_f32(line + i), weights, 0));
      const float32x4_t b = Apart(vmulq_lane_f32(vld1q_f32(line + i + 1), weights, 1));
      vst1q_f32(out + i, vaddq_f32(vaddq_f32(vld1q_f32(out + i), a), b));
    }
    for (; i < count; ++i) out[i] += line[i] * older + line[i + 1] * newer;
  }

  static inline float32x4_t Apart(float32x4_t x) {
    asm("" : "+w"(x));
    return x;
  }
#endif

  static constexpr uint32_t kSlowIncrement = uint32_t(67289.0 * 48000 / PLAITS_SAMPLE_RATE);
  static constexpr uint32_t kFastIncrement = uint32_t(589980.0 * 48000 / PLAITS_SAMPLE_RATE);
  static constexpr float kCenter = 192.0f * kRateRatio;

  E engine_;

  float amount_;
  float depth_;
  
  uint32_t phase_1_;
  uint32_t phase_2_;
#ifdef TWILL_VITA_NEON
  int ring_pos_ = 0;
#endif
  
  DISALLOW_COPY_AND_ASSIGN(Ensemble);
};

}  // namespace plaits

#endif  // PLAITS_DSP_FX_ENSEMBLE_H_