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
// Approximative low pass gate.

#ifndef PLAITS_DSP_FX_LOW_PASS_GATE_H_
#define PLAITS_DSP_FX_LOW_PASS_GATE_H_

#include <algorithm>

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/filter.h"
#include "stmlib/dsp/parameter_interpolator.h"

namespace plaits {
  
class LowPassGate {
  friend struct WaveGroup;
 public:
  LowPassGate() { }
  ~LowPassGate() { }
  
  void Init() {
    previous_gain_ = 0.0f;
    filter_frequency_ = -1.0f;
    filter_.Init();
  }
  
  void Process(
      float gain,
      float frequency,
      float hf_bleed,
      float* in_out,
      size_t size) {
    stmlib::ParameterInterpolator gain_modulation(&previous_gain_, gain, size);
    SetFilter(frequency);
    while (size--) {
      const float s = *in_out * gain_modulation.Next();
      const float lp = filter_.Process<stmlib::FILTER_MODE_LOW_PASS>(s);
      *in_out++ = lp + (s - lp) * hf_bleed;
    }
  }
  
  void ProcessMain(LowPassGate& other, float gain, float aux_gain, float frequency, float bleed,
                   const float* in, const float* aux, short* out, size_t size) {
    stmlib::ParameterInterpolator a(&previous_gain_, gain, size);
    stmlib::ParameterInterpolator b(&other.previous_gain_, aux_gain, size);
    SetFilter(frequency);
    other.SetFilter(frequency);
#ifdef TWILL_VITA_NEON
    stmlib::SvfPair filters(filter_, other.filter_);
    for (size_t i = 0; i < size; ++i) {
      auto input = vmul_f32(float32x2_t{in[i], aux[i]}, float32x2_t{a.Next(), b.Next()});
      auto lp = filters.Process<stmlib::FILTER_MODE_LOW_PASS>(input);
      auto sample = vmla_n_f32(lp, vsub_f32(input, lp), bleed);
      out[2 * i] = stmlib::Clip16(1 + static_cast<int32_t>(sample[0]));
    }
#else
    for (size_t i = 0; i < size; ++i) {
      const float s = in[i] * a.Next();
      const float t = aux[i] * b.Next();
      const float lp = filter_.Process<stmlib::FILTER_MODE_LOW_PASS>(s);
      other.filter_.Process<stmlib::FILTER_MODE_LOW_PASS>(t);
      out[2 * i] = stmlib::Clip16(1 + static_cast<int32_t>(lp + (s - lp) * bleed));
    }
#endif
  }

  void ProcessPair(
      LowPassGate& other,
      float gain,
      float aux_gain,
      float frequency,
      float hf_bleed,
      float* in,
      float* aux_in,
      short* out,
      short* aux_out,
      size_t size,
      size_t stride) {
    stmlib::ParameterInterpolator a(&previous_gain_, gain, size);
    stmlib::ParameterInterpolator b(&other.previous_gain_, aux_gain, size);
    SetFilter(frequency);
    other.SetFilter(frequency);
    while (size--) {
      const float s = *in++ * a.Next();
      const float t = *aux_in++ * b.Next();
      const float lp = filter_.Process<stmlib::FILTER_MODE_LOW_PASS>(s);
      const float lp_aux = other.filter_.Process<stmlib::FILTER_MODE_LOW_PASS>(t);
      *out = stmlib::Clip16(1 + static_cast<int32_t>(lp + (s - lp) * hf_bleed));
      *aux_out = stmlib::Clip16(1 + static_cast<int32_t>(lp_aux + (t - lp_aux) * hf_bleed));
      out += stride;
      aux_out += stride;
    }
  }

  void Process(
      float gain,
      float frequency,
      float hf_bleed,
      float* in,
      short* out,
      size_t size,
      size_t stride) {
    stmlib::ParameterInterpolator gain_modulation(&previous_gain_, gain, size);
    SetFilter(frequency);
    while (size--) {
      const float s = *in++ * gain_modulation.Next();
      const float lp = filter_.Process<stmlib::FILTER_MODE_LOW_PASS>(s);
      *out = stmlib::Clip16(1 + static_cast<int32_t>(lp + (s - lp) * hf_bleed));
      out += stride;
    }
  }
  
#ifdef TWILL_VITA_NEON
  void Shape(float gain, float frequency, float bleed, float* x, int size) {
    const auto apart = [](float value) {
      asm("" : "+t"(value));
      return value;
    };
    SetFilter(frequency);
    const float step = (gain - previous_gain_) / static_cast<float>(size);
    const float g = filter_.g(), sum = g + filter_.r(), gh = g * filter_.h(), keep = 1.0f - gh * sum;
    const float band_band = 2.0f * keep - 1.0f, band_low = 4.0f * gh, band_in = 2.0f * gh;
    const float low_band = g * keep, low_in = g * gh, low_low = 1.0f - 2.0f * low_in, open = 1.0f - bleed;
    float level = previous_gain_, band = filter_.band_state(), low = 0.5f * filter_.low_state();
#pragma GCC unroll 4
    for (int i = 0; i < size; ++i) {
      level += step;
      const float in = apart(x[i] * level);
      const float a = apart(band * band_band), b = apart(low * band_low), c = apart(band * low_band);
      const float d = apart(low * low_low), e = apart(in * band_in), f = apart(in * low_in), before = low;
      band = apart(a - b) + e;
      low = apart(c + d) + f;
      x[i] = apart((before + low) * open) + apart(in * bleed);
    }
    previous_gain_ = gain;
    filter_.band_state() = band;
    filter_.low_state() = 2.0f * low;
  }
#endif

 private:
  void SetFilter(float frequency) {
    if (frequency == filter_frequency_) return;
    filter_frequency_ = frequency;
    filter_.set_f_q<stmlib::FREQUENCY_DIRTY>(frequency, 0.4f);
  }

  float previous_gain_;
  float filter_frequency_;
  stmlib::Svf filter_;
  
  DISALLOW_COPY_AND_ASSIGN(LowPassGate);
};

}  // namespace plaits

#endif  // PLAITS_DSP_FX_LOW_PASS_GATE_H_
