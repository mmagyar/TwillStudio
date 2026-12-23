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
// Resonator, taken from Rings' code but with fixed position.

#ifndef PLAITS_DSP_PHYSICAL_MODELLING_RESONATOR_H_
#define PLAITS_DSP_PHYSICAL_MODELLING_RESONATOR_H_

#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

#include "stmlib/dsp/filter.h"

namespace plaits {

const int kMaxNumModes = 24;
const int kModeBatchSize = 4;

// We render 4 modes simultaneously since there are enough registers to hold
// all state variables.
template<int batch_size>
class ResonatorSvf {
 public:
  ResonatorSvf() { }
  ~ResonatorSvf() { }
  
  void Init() {
    for (int i = 0; i < batch_size; ++i) {
      state_1_[i] = state_2_[i] = 0.0f;
    }
  }
  
  template<stmlib::FilterMode mode, bool add>
  void Process(
      const float* f,
      const float* q,
      const float* gain,
      const float* in,
      float* out,
      size_t size) {
#ifdef TWILL_VITA_NEON
    if (batch_size == 4 && mode == stmlib::FILTER_MODE_BAND_PASS && add) {
      ProcessBandPass(f, q, gain, in, out, size);
      return;
    }
#endif
    float g[batch_size];
    float r[batch_size];
    float r_plus_g[batch_size];
    float h[batch_size];
    float state_1[batch_size];
    float state_2[batch_size];
    float gains[batch_size];
    for (int i = 0; i < batch_size; ++i) {
      g[i] = stmlib::OnePole::tan<stmlib::FREQUENCY_FAST>(f[i]);
      r[i] = 1.0f / q[i];
      h[i] = 1.0f / (1.0f + r[i] * g[i] + g[i] * g[i]);
      r_plus_g[i] = r[i] + g[i];
      state_1[i] = state_1_[i];
      state_2[i] = state_2_[i];
      gains[i] = gain[i];
    }
    
    while (size--) {
      float s_in = *in++;
      float s_out = 0.0f;
      for (int i = 0; i < batch_size; ++i) {
        const float hp = (s_in - r_plus_g[i] * state_1[i] - state_2[i]) * h[i];
        const float bp = g[i] * hp + state_1[i];
        state_1[i] = g[i] * hp + bp;
        const float lp = g[i] * bp + state_2[i];
        state_2[i] = g[i] * bp + lp;
        s_out += gains[i] * ((mode == stmlib::FILTER_MODE_LOW_PASS) ? lp : bp);
      }
      if (add) {
        *out++ += s_out;
      } else {
        *out++ = s_out;
      }
    }
    for (int i = 0; i < batch_size; ++i) {
      state_1_[i] = state_1[i];
      state_2_[i] = state_2[i];
    }
  }
  
 private:
#ifdef TWILL_VITA_NEON
  static float32x4_t Reciprocal(float32x4_t x) {
    float32x4_t y = vrecpeq_f32(x);
    y = vmulq_f32(y, vrecpsq_f32(x, y));
    return vmulq_f32(y, vrecpsq_f32(x, y));
  }

  void ProcessBandPass(
      const float* f,
      const float* q,
      const float* gain,
      const float* in,
      float* out,
      size_t size) {
    const float32x4_t one = vdupq_n_f32(1.0f);
    const float32x4_t frequency = vld1q_f32(f);
    const float32x4_t f2 = vmulq_f32(frequency, frequency);
    const float a = 3.260e-01f * M_PI_POW_3;
    const float b = 1.823e-01f * M_PI_POW_5;
    float32x4_t g = vmlaq_n_f32(vdupq_n_f32(a), f2, b);
    g = vmlaq_f32(vdupq_n_f32(M_PI_F), f2, g);
    g = vmulq_f32(frequency, g);
    const float32x4_t r_plus_g = vaddq_f32(Reciprocal(vld1q_f32(q)), g);
    const float32x4_t h = Reciprocal(vmlaq_f32(one, r_plus_g, g));
    const float32x4_t g_h = vmulq_f32(g, h);
    const float32x4_t gains = vld1q_f32(gain);
    float32x4_t state_1 = vld1q_f32(state_1_);
    float32x4_t state_2 = vld1q_f32(state_2_);
    for (size_t i = 0; i < size; ++i) {
      float32x4_t hp = vsubq_f32(vld1q_dup_f32(in + i), state_2);
      hp = vmlsq_f32(hp, r_plus_g, state_1);
      const float32x4_t step = vmulq_f32(g_h, hp);
      const float32x4_t bp = vaddq_f32(step, state_1);
      state_1 = vaddq_f32(step, bp);
      const float32x4_t rise = vmulq_f32(g, bp);
      state_2 = vaddq_f32(state_2, vaddq_f32(rise, rise));
      const float32x4_t scaled = vmulq_f32(gains, bp);
      float32x2_t sum = vadd_f32(vget_low_f32(scaled), vget_high_f32(scaled));
      sum = vpadd_f32(sum, sum);
      vst1_lane_f32(out + i, vadd_f32(sum, vld1_dup_f32(out + i)), 0);
    }
    vst1q_f32(state_1_, state_1);
    vst1q_f32(state_2_, state_2);
  }

#endif
  float state_1_[batch_size];
  float state_2_[batch_size];
  
  DISALLOW_COPY_AND_ASSIGN(ResonatorSvf);
};

class Resonator {
 public:
  Resonator() { }
  ~Resonator() { }
  
  void Init(float position, int resolution);
  void Process(
      float f0,
      float structure,
      float brightness,
      float damping,
      const float* in,
      float* out,
      size_t size);
  
 private:
  int resolution_;
  
  float mode_amplitude_[kMaxNumModes];
  ResonatorSvf<kModeBatchSize> mode_filters_[kMaxNumModes / kModeBatchSize];
  
  DISALLOW_COPY_AND_ASSIGN(Resonator);
};

}  // namespace plaits

#endif  // PLAITS_DSP_PHYSICAL_MODELLING_RESONATOR_H_
