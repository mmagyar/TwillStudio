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
    for (int k = 0; k < 3; ++k) previous_[k] = UINT32_MAX;
    cached_depth_ = -1.0f;
    ring_pos_ = 0;
#endif
  }
  
  void Reset() {
    engine_.Clear();
#ifdef TWILL_VITA_NEON
    for (int k = 0; k < 3; ++k) previous_[k] = UINT32_MAX;
    cached_depth_ = -1.0f;
    ring_pos_ = 0;
#endif
  }
  
  void Process(float* left, float* right, size_t size) {
#ifdef TWILL_VITA_NEON
    ProcessNeon(left, right, size);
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
  __attribute__((noinline)) void ProcessNeon(float* left, float* right, size_t size) {
    typedef E::Reserve<511, E::Reserve<511> > Memory;
    E::DelayLine<Memory, 0> line_l;
    E::DelayLine<Memory, 1> line_r;
    E::Context c;

    static_assert(decltype(line_r)::base == 512);
    const float dry_amount = 1.0f - amount_ * 0.5f;
    const float a = depth_ * (160.0f * kRateRatio);
    const float b = depth_ * (16.0f * kRateRatio);
    constexpr uint32_t shift = 32 - kSineLUTBits;
    if (depth_ != cached_depth_) {
      for (int k = 0; k < 3; ++k) previous_[k] = UINT32_MAX;
      cached_depth_ = depth_;
    }
    float* const ring = engine_.raw_buffer();
    int32_t rp = ring_pos_;
    for (size_t j = 0; j < size; ++j) {
      rp = (rp - 1) & 511;
      const float left_in = left[j];
      const float right_in = right[j];
      vst1_f32(ring + 2 * rp, float32x2_t{left_in, right_in});
      phase_1_ += kSlowIncrement;
      phase_2_ += kFastIncrement;
      auto tap = [&](int k, uint32_t step) {
        uint32_t slow = (phase_1_ + step) >> shift;
        uint32_t fast = (phase_2_ + step) >> shift;
        uint32_t key = (slow << kSineLUTBits) | fast;
        if (key != previous_[k]) {
          float offset = (lut_sine[slow] * a + lut_sine[fast] * b) + kCenter;
          integral_[k] = int(offset);
          fraction_[k] = offset - float(integral_[k]);
          older_[k] = vld1_f32(ring + 2 * ((rp + integral_[k] + 1) & 511));
          previous_[k] = key;
        }
        auto curr = vld1_f32(ring + 2 * ((rp + integral_[k]) & 511));
        auto val = vmla_n_f32(curr, vsub_f32(older_[k], curr), fraction_[k]);
        older_[k] = curr;
        return val;
      };
      auto wet = vmul_n_f32(tap(0, 0), 0.33f);
      wet = vmla_n_f32(wet, tap(1, 1417339207u), 0.33f);
      wet = vmla_n_f32(wet, vrev64_f32(tap(2, 2834678415u)), 0.33f);
      auto dry = float32x2_t{left_in, right_in};
      auto mix = vmla_n_f32(vmul_n_f32(wet, amount_), dry, dry_amount);
      left[j] = mix[0];
      right[j] = mix[1];
    }
    ring_pos_ = rp;
  }
#endif
  inline void set_amount(float amount) {
    amount_ = amount;
  }
  
  inline void set_depth(float depth) {
    depth_ = depth;
  }
  
 private:
  static constexpr uint32_t kSlowIncrement = uint32_t(67289.0 * 48000 / PLAITS_SAMPLE_RATE);
  static constexpr uint32_t kFastIncrement = uint32_t(589980.0 * 48000 / PLAITS_SAMPLE_RATE);
  static constexpr float kCenter = 192.0f * kRateRatio;

  E engine_;

  float amount_;
  float depth_;
  
  uint32_t phase_1_;
  uint32_t phase_2_;
#ifdef TWILL_VITA_NEON
  uint32_t previous_[3];
  float fraction_[3];
  int integral_[3];
  float32x2_t older_[3];
  float cached_depth_ = -1.0f;
  int32_t ring_pos_ = 0;
#endif
  
  DISALLOW_COPY_AND_ASSIGN(Ensemble);
};

}  // namespace plaits

#endif  // PLAITS_DSP_FX_ENSEMBLE_H_