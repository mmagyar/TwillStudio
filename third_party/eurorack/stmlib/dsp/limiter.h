// Copyright 2015 Emilie Gillet.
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
// Limiter.

#ifndef STMLIB_DSP_LIMITER_H_
#define STMLIB_DSP_LIMITER_H_

#include "stmlib/stmlib.h"

#include <algorithm>
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/filter.h"

namespace stmlib {

class Limiter {
 public:
  Limiter() { }
  ~Limiter() { }

  void Init() {
    peak_ = 0.5f;
  }

  void Process(float pre_gain, float* in_out, size_t size,
               float rise = 0.05f, float fall = 0.00002f) {
    float peak = peak_;
#ifdef TWILL_VITA_NEON
    if (size >= 4 && Falling(pre_gain, in_out, size, peak * (1.0f - fall * static_cast<float>(size)))) {
      const size_t whole = size & ~size_t(3);
      peak = peak > 1.0f ? Fall<true>(pre_gain, in_out, whole, peak, fall)
                         : Fall<false>(pre_gain, in_out, whole, peak, fall);
      in_out += whole;
      size -= whole;
    }
#endif
    while (size--) {
      Step(pre_gain, in_out++, &peak, rise, fall);
    }
    peak_ = peak;
  }

 private:
  static inline void Step(float pre_gain, float* in_out, float* peak, float rise, float fall) {
    float s = *in_out * pre_gain;
    SLOPE(*peak, fabsf(s), rise, fall);
    float gain = (*peak <= 1.0f ? 1.0f : 1.0f / *peak);
    *in_out = s * gain * 0.8f;
  }

#ifdef TWILL_VITA_NEON
  static inline bool Falling(float pre_gain, const float* in, size_t size, float peak) {
    float32x4_t top = vdupq_n_f32(0.0f);
    for (size_t i = 0; i + 4 <= size; i += 4) top = vmaxq_f32(top, vabsq_f32(vld1q_f32(in + i)));
    const float32x2_t pair = vpmax_f32(vget_low_f32(top), vget_high_f32(top));
    return vget_lane_f32(vpmax_f32(pair, pair), 0) * fabsf(pre_gain) <= peak;
  }

  template <bool limiting>
  static inline float Fall(float pre_gain, float* in_out, size_t size, float start, float fall) {
    const float square = fall * fall;
    const float32x4_t loss = {fall, 2.0f * fall - square, 3.0f * fall - 3.0f * square, 4.0f * fall - 6.0f * square};
    const float32x4_t zero = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f), two = vdupq_n_f32(2.0f);
    const float32x4_t level_scale = vdupq_n_f32(fabsf(pre_gain) * fall), scale = vdupq_n_f32(pre_gain * 0.8f);
    float32x2_t peak = vdup_n_f32(start);
    for (size_t i = 0; i < size; i += 4) {
      const float32x4_t in = vld1q_f32(in_out + i);
      const float32x4_t lost = vmulq_lane_f32(loss, peak, 1);
      const float32x4_t level = vmulq_f32(vabsq_f32(in), level_scale);
      const float32x4_t pairs = vaddq_f32(level, vextq_f32(zero, level, 3));
      const float32x4_t peaks = vaddq_f32(vdupq_lane_f32(peak, 1), vsubq_f32(vaddq_f32(pairs, vextq_f32(zero, pairs, 2)), lost));
      peak = vget_high_f32(peaks);
      float32x4_t out = vmulq_f32(in, scale);
      if (limiting) {
        const float32x4_t limited = vmaxq_f32(peaks, one);
        float32x4_t gain = vrecpeq_f32(limited);
        gain = vmulq_f32(gain, vsubq_f32(two, vmulq_f32(limited, gain)));
        gain = vmulq_f32(gain, vsubq_f32(two, vmulq_f32(limited, gain)));
        out = vmulq_f32(out, gain);
      }
      vst1q_f32(in_out + i, out);
    }
    return vget_lane_f32(peak, 1);
  }
#endif

  float peak_;

  DISALLOW_COPY_AND_ASSIGN(Limiter);
};

}  // namespace stmlib

#endif  // STMLIB_DSP_LIMITER_H_
