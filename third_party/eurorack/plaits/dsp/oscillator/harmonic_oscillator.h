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
// Harmonic oscillator based on Chebyshev polynomials.
// Works well for a small number of harmonics. For the higher order harmonics,
// we need to reinitialize the recurrence by computing two high harmonics.

#ifndef PLAITS_DSP_OSCILLATOR_HARMONIC_OSCILLATOR_H_
#define PLAITS_DSP_OSCILLATOR_HARMONIC_OSCILLATOR_H_

#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"

#include "plaits/dsp/oscillator/sine_oscillator.h"

namespace plaits {

#ifdef TWILL_VITA_NEON
inline float32x4_t SineOfPositive(float32x4_t turns) {
  const float32x4_t half = vdupq_n_f32(0.5f);
  const float32x4_t whole = vcvtq_f32_s32(vcvtq_s32_f32(vaddq_f32(turns, half)));
  const float32x4_t wrapped = vsubq_f32(turns, whole);
  float32x4_t x = vabsq_f32(wrapped);
  x = vminq_f32(x, vsubq_f32(half, x));
  const float32x4_t x2 = vmulq_f32(x, x);
  float32x4_t y = vmlaq_n_f32(vdupq_n_f32(-76.5497822f), x2, 39.5367047f);
  y = vmlaq_f32(vdupq_n_f32(81.6010041f), y, x2);
  y = vmlaq_f32(vdupq_n_f32(-41.3416550f), y, x2);
  y = vmlaq_f32(vdupq_n_f32(6.28318516f), y, x2);
  y = vmulq_f32(y, x);
  return vbslq_f32(vcltq_f32(wrapped, vdupq_n_f32(0.0f)), vnegq_f32(y), y);
}
#endif

template<int num_harmonics>
class HarmonicOscillator {
 public:
  HarmonicOscillator() { }
  ~HarmonicOscillator() { }

  void Init() {
    phase_ = 0.0f;
    frequency_ = 0.0f;
    for (int i = 0; i < num_harmonics; ++i) {
      amplitude_[i] = 0.0f;
    }
  }
  
  template<int first_harmonic_index>
  void Render(
      float frequency,
      const float* amplitudes,
      float* out,
      size_t size) {
    if (frequency >= 0.5f) {
      frequency = 0.5f;
    }
#ifdef TWILL_VITA_NEON
    if (size == 12) {
      RenderNeon<first_harmonic_index>(frequency, amplitudes, out);
      return;
    }
#endif

    stmlib::ParameterInterpolator am[num_harmonics];
    stmlib::ParameterInterpolator fm(&frequency_, frequency, size);
    
    for (int i = 0; i < num_harmonics; ++i) {
      float f = frequency * static_cast<float>(first_harmonic_index + i);
      if (f >= 0.5f) {
        f = 0.5f;
      }
      am[i].Init(&amplitude_[i], amplitudes[i] * (1.0f - f * 2.0f), size);
    }

    while (size--) {
      phase_ += fm.Next();
      if (phase_ >= 1.0f) {
        phase_ -= 1.0f;
      }
      const float two_x = 2.0f * SineNoWrap(phase_);
      float previous, current;
      if (first_harmonic_index == 1) {
        previous = 1.0f;
        current = two_x * 0.5f;
      } else {
        const float k = first_harmonic_index;
        previous = Sine(phase_ * (k - 1.0f) + 0.25f);
        current = Sine(phase_ * k);
      }
      
      float sum = 0.0f;
      for (int i = 0; i < num_harmonics; ++i) {
        sum += am[i].Next() * current;
        float temp = current;
        current = two_x * current - previous;
        previous = temp;
      }
      if (first_harmonic_index == 1) {
        *out++ = sum;
      } else {
        *out++ += sum;
      }
    }
  }

#ifdef TWILL_VITA_NEON
  static void RenderPair(
      HarmonicOscillator& low,
      HarmonicOscillator& high,
      float frequency,
      const float* amplitudes,
      float* out) {
    if (frequency >= 0.5f) {
      frequency = 0.5f;
    }
    Recurrence recurrence;
    low.Start<1>(frequency, recurrence);
    low.Sum<1>(frequency, amplitudes, out, recurrence);
    high.Sum<num_harmonics + 1>(frequency, amplitudes + num_harmonics, out, recurrence);
    high.phase_ = low.phase_;
    high.frequency_ = low.frequency_;
  }
#endif

 private:
#ifdef TWILL_VITA_NEON
  struct Recurrence {
    alignas(16) float two_x[12], before[12], now[12];
  };

  template<int first_harmonic_index>
  void RenderNeon(float frequency, const float* amplitudes, float* out) {
    Recurrence recurrence;
    Start<first_harmonic_index>(frequency, recurrence);
    Sum<first_harmonic_index>(frequency, amplitudes, out, recurrence);
  }

  template<int first_harmonic_index>
  void Start(float frequency, Recurrence& recurrence) {
    float f = frequency_;
    const float slope = (frequency - f) * (1.0f / 12.0f);
    alignas(16) float phases[12];
    for (int i = 0; i < 12; ++i) {
      f += slope;
      phase_ += f;
      if (phase_ >= 1.0f) phase_ -= 1.0f;
      phases[i] = phase_;
    }
    frequency_ = f;
    for (int i = 0; i < 12; i += 4) {
      const float32x4_t phase = vld1q_f32(phases + i);
      const float32x4_t x = SineOfPositive(phase);
      vst1q_f32(recurrence.two_x + i, vaddq_f32(x, x));
      if (first_harmonic_index == 1) {
        vst1q_f32(recurrence.before + i, vdupq_n_f32(1.0f));
        vst1q_f32(recurrence.now + i, x);
      } else {
        const float k = first_harmonic_index;
        const float32x4_t quarter = vdupq_n_f32(0.25f);
        vst1q_f32(recurrence.before + i, SineOfPositive(vmlaq_n_f32(quarter, phase, k - 1.0f)));
        vst1q_f32(recurrence.now + i, SineOfPositive(vmulq_n_f32(phase, k)));
      }
    }
  }

  template<int first_harmonic_index>
  void Sum(float frequency, const float* amplitudes, float* out, Recurrence& recurrence) {
    const float per_sample = 1.0f / 12.0f;
    float* const two_x = recurrence.two_x;
    float* const before = recurrence.before;
    float* const now = recurrence.now;

    const float32x4_t x0 = vld1q_f32(two_x), x1 = vld1q_f32(two_x + 4), x2 = vld1q_f32(two_x + 8);
    float32x4_t p0 = vld1q_f32(before), p1 = vld1q_f32(before + 4), p2 = vld1q_f32(before + 8);
    float32x4_t c0 = vld1q_f32(now), c1 = vld1q_f32(now + 4), c2 = vld1q_f32(now + 8);
    float32x4_t s0 = vdupq_n_f32(0.0f), s1 = s0, s2 = s0;
    if (first_harmonic_index != 1) {
      s0 = vld1q_f32(out);
      s1 = vld1q_f32(out + 4);
      s2 = vld1q_f32(out + 8);
    }
    const float32x4_t ramp = {1.0f, 2.0f, 3.0f, 4.0f};
    for (int i = 0; i < num_harmonics; ++i) {
      float partial = frequency * static_cast<float>(first_harmonic_index + i);
      if (partial >= 0.5f) partial = 0.5f;
      const float target = amplitudes[i] * (1.0f - partial * 2.0f);
      const float32x4_t step = vdupq_n_f32((target - amplitude_[i]) * per_sample);
      const float32x4_t step4 = vmulq_n_f32(step, 4.0f);
      const float32x4_t a0 = vmlaq_f32(vdupq_n_f32(amplitude_[i]), step, ramp);
      const float32x4_t a1 = vaddq_f32(a0, step4);
      const float32x4_t a2 = vaddq_f32(a1, step4);
      amplitude_[i] = target;
      s0 = vmlaq_f32(s0, a0, c0);
      s1 = vmlaq_f32(s1, a1, c1);
      s2 = vmlaq_f32(s2, a2, c2);
      const float32x4_t n0 = vsubq_f32(vmulq_f32(x0, c0), p0);
      const float32x4_t n1 = vsubq_f32(vmulq_f32(x1, c1), p1);
      const float32x4_t n2 = vsubq_f32(vmulq_f32(x2, c2), p2);
      p0 = c0;
      p1 = c1;
      p2 = c2;
      c0 = n0;
      c1 = n1;
      c2 = n2;
    }
    vst1q_f32(out, s0);
    vst1q_f32(out + 4, s1);
    vst1q_f32(out + 8, s2);
    vst1q_f32(before, p0);
    vst1q_f32(before + 4, p1);
    vst1q_f32(before + 8, p2);
    vst1q_f32(now, c0);
    vst1q_f32(now + 4, c1);
    vst1q_f32(now + 8, c2);
  }

#endif
  // Oscillator state.
  float phase_;

  // For interpolation of parameters.
  float frequency_;
  float amplitude_[num_harmonics];
  
  DISALLOW_COPY_AND_ASSIGN(HarmonicOscillator);
};

}  // namespace plaits

#endif  // PLAITS_DSP_OSCILLATOR_HARMONIC_OSCILLATOR_H_
