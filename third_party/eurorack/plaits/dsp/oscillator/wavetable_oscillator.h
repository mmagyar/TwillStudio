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
// Integrated wavetable synthesis.

#ifndef PLAITS_DSP_OSCILLATOR_WAVETABLE_OSCILLATOR_H_
#define PLAITS_DSP_OSCILLATOR_WAVETABLE_OSCILLATOR_H_

#include <algorithm>
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#include <cmath>
#endif

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"

#include "plaits/dsp/oscillator/oscillator.h"

namespace plaits {

class Differentiator {
  friend struct WaveGroup;
  template<size_t, size_t, bool, bool> friend class WavetableOscillator;
 public:
  Differentiator() { }
  ~Differentiator() { }

  void Init() {
    previous_ = 0.0f;
    lp_ = 0.0f;
  }
  
  float Process(float coefficient, float s) {
    ONE_POLE(lp_, s - previous_, coefficient);
    previous_ = s;
    return lp_;
  }

  void Settle(float sample, float slope) {
    previous_ = sample;
    lp_ = slope;
  }
 private:
  float lp_;
  float previous_;

  DISALLOW_COPY_AND_ASSIGN(Differentiator);
};

template<typename T>
inline float InterpolateWave(
    const T* table,
    int32_t index_integral,
    float index_fractional) {
  float a = static_cast<float>(table[index_integral]);
  float b = static_cast<float>(table[index_integral + 1]);
  float t = index_fractional;
  return a + (b - a) * t;
}

template<typename T>
inline float InterpolateWaveHermite(
    const T* table,
    int32_t index_integral,
    float index_fractional) {
  const float xm1 = static_cast<float>(table[index_integral]);
  const float x0 = static_cast<float>(table[index_integral + 1]);
  const float x1 = static_cast<float>(table[index_integral + 2]);
  const float x2 = static_cast<float>(table[index_integral + 3]);
  const float c = (x1 - xm1) * 0.5f;
  const float v = x0 - x1;
  const float w = c + v;
  const float a = w + v + (x2 - x0) * 0.5f;
  const float b_neg = w + a;
  const float f = index_fractional;
  return (((a * f) - b_neg) * f + c) * f + x0;
}

template<
    size_t wavetable_size,
    size_t num_waves,
    bool approximate_scale=true,
    bool attenuate_high_frequencies=true>
class WavetableOscillator {
 public:
  WavetableOscillator() { }
  ~WavetableOscillator() { }

  void Init() {
    phase_ = 0.0f;
    frequency_ = 0.0f;
    amplitude_ = 0.0f;
    waveform_ = 0.0f;
    lp_ = 0.0f;
#ifdef TWILL_VITA_NEON
    skipped_ = false;
#endif
    differentiator_.Init();
  }
  
  void Render(
      float frequency,
      float amplitude,
      float waveform,
      const int16_t* const* wavetable,
      float* out,
      size_t size) {
    CONSTRAIN(frequency, 0.0000001f, kMaxFrequency)

    if (attenuate_high_frequencies) {
      amplitude *= 1.0f - (2.0f * kRateRatio) * frequency;
    }
    if (approximate_scale) {
      amplitude *= 1.0f / (frequency * 131072.0f);
    }

    stmlib::ParameterInterpolator frequency_modulation(
        &frequency_,
        frequency,
        size);
    stmlib::ParameterInterpolator amplitude_modulation(
        &amplitude_,
        amplitude,
        size);
    stmlib::ParameterInterpolator waveform_modulation(
        &waveform_,
        waveform * float(num_waves - 1.0001f),
        size);
    
    float lp = lp_;
    float phase = phase_;
    while (size--) {
      const float f0 = frequency_modulation.Next();
      const float cutoff = std::min(float(wavetable_size) * f0, 1.0f);
      const float scale = approximate_scale ? 1.0f : 1.0f / (f0 * 131072.0f);
      
      phase += f0;
      if (phase >= 1.0f) {
        phase -= 1.0f;
      }
      
      const float waveform = waveform_modulation.Next();
      MAKE_INTEGRAL_FRACTIONAL(waveform);
      
      const float p = phase * float(wavetable_size);
      MAKE_INTEGRAL_FRACTIONAL(p);
      
      const float x0 = InterpolateWave(
          wavetable[waveform_integral], p_integral, p_fractional);
      const float x1 = InterpolateWave(
          wavetable[waveform_integral + 1], p_integral, p_fractional);
      
      const float s = differentiator_.Process(
          cutoff,
          (x0 + (x1 - x0) * waveform_fractional) * scale);
      ONE_POLE(lp, s, cutoff);
      *out++ += amplitude_modulation.Next() * lp;
    }
    lp_ = lp;
    phase_ = phase;
  }

#ifdef TWILL_VITA_NEON
  bool Silent() const { return fabsf(amplitude_) < 1.0e-9f; }

  void Skip(float frequency, float waveform, size_t size) {
    CONSTRAIN(frequency, 0.0000001f, kMaxFrequency)
    const float frames = static_cast<float>(size);
    phase_ += frames * frequency_ + 0.5f * (frames + 1.0f) * (frequency - frequency_);
    phase_ -= static_cast<float>(static_cast<int>(phase_));
    frequency_ = frequency;
    waveform_ = waveform * float(num_waves - 1.0001f);
    skipped_ = true;
  }

  void Resume(const int16_t* const* wavetable) {
    if (!skipped_) return;
    skipped_ = false;
    constexpr float kSettlingTimeConstants = 6.0f;
    constexpr int kMaxSettlingFrames = 192;
    const float cutoff = std::min(float(wavetable_size) * frequency_, 1.0f);
    const int settling_frames = 1 + int(std::min(kSettlingTimeConstants / cutoff, float(kMaxSettlingFrames)));
    float phase = phase_ - float(settling_frames) * frequency_;
    phase -= static_cast<float>(static_cast<int>(phase));
    if (phase < 0.0f) phase += 1.0f;
    const float slope = Read(wavetable, phase + frequency_) - Read(wavetable, phase);
    differentiator_.Settle(Read(wavetable, phase), slope);
    lp_ = slope;
    for (int i = 0; i < settling_frames; ++i) {
      phase += frequency_;
      if (phase >= 1.0f) phase -= 1.0f;
      ONE_POLE(lp_, differentiator_.Process(cutoff, Read(wavetable, phase)), cutoff);
    }
  }

  __attribute__((noinline)) static void AddFour(
      WavetableOscillator* const* voices,
      const float* frequencies,
      const float* gains,
      float waveform,
      const int16_t* const* wavetable,
      float* out) {
    static_assert(approximate_scale && attenuate_high_frequencies);
    constexpr int kFrames = 12;
    const float per_sample = 1.0f / 12.0f;
    alignas(16) float load[7][4], target[3][4];
    for (int i = 0; i < 4; ++i) {
      const WavetableOscillator& voice = *voices[i];
      float frequency = frequencies[i];
      CONSTRAIN(frequency, 0.0000001f, kMaxFrequency)
      target[0][i] = frequency;
      target[1][i] = gains[i] * (1.0f - (2.0f * kRateRatio) * frequency) / (frequency * 131072.0f);
      target[2][i] = waveform * float(num_waves - 1.0001f);
      load[0][i] = voice.frequency_;
      load[1][i] = voice.amplitude_;
      load[2][i] = voice.waveform_;
      load[3][i] = voice.phase_;
      load[4][i] = voice.differentiator_.previous_;
      load[5][i] = voice.differentiator_.lp_;
      load[6][i] = voice.lp_;
    }
    float32x4_t value[3], step[3];
    for (int i = 0; i < 3; ++i) {
      value[i] = vld1q_f32(load[i]);
      step[i] = vmulq_n_f32(vsubq_f32(vld1q_f32(target[i]), value[i]), per_sample);
    }
    float32x4_t phase = vld1q_f32(load[3]);
    alignas(16) int32_t sample[kFrames][4], wave[kFrames][4];
    float32x4_t sample_fraction[kFrames], wave_fraction[kFrames];
    const float32x4_t one = vdupq_n_f32(1.0f);
    float32x4_t frequency = value[0], position = value[2];
    for (int j = 0; j < kFrames; ++j) {
      frequency = vaddq_f32(frequency, step[0]);
      phase = vaddq_f32(phase, frequency);
      const uint32x4_t wrap = vandq_u32(vcgeq_f32(phase, one), vreinterpretq_u32_f32(one));
      phase = vsubq_f32(phase, vreinterpretq_f32_u32(wrap));
      const float32x4_t p = vmulq_n_f32(phase, float(wavetable_size));
      const int32x4_t p_integral = vcvtq_s32_f32(p);
      vst1q_s32(sample[j], p_integral);
      sample_fraction[j] = vsubq_f32(p, vcvtq_f32_s32(p_integral));
      position = vaddq_f32(position, step[2]);
      const int32x4_t w_integral = vcvtq_s32_f32(position);
      vst1q_s32(wave[j], w_integral);
      wave_fraction[j] = vsubq_f32(position, vcvtq_f32_s32(w_integral));
    }
    vst1q_f32(load[3], phase);

    float32x4_t amplitude = value[1];
    float32x4_t previous = vld1q_f32(load[4]);
    float32x4_t slope = vld1q_f32(load[5]);
    float32x4_t lp = vld1q_f32(load[6]);
    frequency = value[0];
    for (int j = 0; j < kFrames; ++j) {
      frequency = vaddq_f32(frequency, step[0]);
      amplitude = vaddq_f32(amplitude, step[1]);
      const float32x4_t cutoff = vminq_f32(vmulq_n_f32(frequency, float(wavetable_size)), one);
      const auto read = [&](int offset) {
        const auto at = [&](int i) {
          return wavetable[wave[j][i] + offset] + sample[j][i];
        };
        int16x4x2_t split = vld2_dup_s16(at(0));
        split = vld2_lane_s16(at(1), split, 1);
        split = vld2_lane_s16(at(2), split, 2);
        split = vld2_lane_s16(at(3), split, 3);
        const float32x4_t a = vcvtq_f32_s32(vmovl_s16(split.val[0]));
        const float32x4_t b = vcvtq_f32_s32(vmovl_s16(split.val[1]));
        return vmlaq_f32(a, vsubq_f32(b, a), sample_fraction[j]);
      };
      const float32x4_t x0 = read(0);
      const float32x4_t x1 = read(1);
      const float32x4_t s = vmlaq_f32(x0, vsubq_f32(x1, x0), wave_fraction[j]);
      slope = vmlaq_f32(slope, vsubq_f32(vsubq_f32(s, previous), slope), cutoff);
      previous = s;
      lp = vmlaq_f32(lp, vsubq_f32(slope, lp), cutoff);
      const float32x4_t scaled = vmulq_f32(amplitude, lp);
      float32x2_t sum = vadd_f32(vget_low_f32(scaled), vget_high_f32(scaled));
      sum = vpadd_f32(sum, sum);
      vst1_lane_f32(out + j, vadd_f32(vld1_dup_f32(out + j), sum), 0);
    }
    vst1q_f32(load[4], previous);
    vst1q_f32(load[5], slope);
    vst1q_f32(load[6], lp);
    for (int i = 0; i < 4; ++i) {
      WavetableOscillator& voice = *voices[i];
      voice.frequency_ = target[0][i];
      voice.amplitude_ = target[1][i];
      voice.waveform_ = target[2][i];
      voice.phase_ = load[3][i];
      voice.differentiator_.previous_ = load[4][i];
      voice.differentiator_.lp_ = load[5][i];
      voice.lp_ = load[6][i];
    }
  }
#endif

 private:
#ifdef TWILL_VITA_NEON
  float Read(const int16_t* const* wavetable, float phase) const {
    if (phase >= 1.0f) phase -= 1.0f;
    const float waveform = waveform_;
    MAKE_INTEGRAL_FRACTIONAL(waveform);
    const float p = phase * float(wavetable_size);
    MAKE_INTEGRAL_FRACTIONAL(p);
    const float x0 = InterpolateWave(wavetable[waveform_integral], p_integral, p_fractional);
    const float x1 = InterpolateWave(wavetable[waveform_integral + 1], p_integral, p_fractional);
    return x0 + (x1 - x0) * waveform_fractional;
  }

  bool skipped_ = false;
#endif
  // Oscillator state.
  float phase_;

  // For interpolation of parameters.
  float frequency_;
  float amplitude_;
  float waveform_;
  float lp_;
  
  Differentiator differentiator_;
  
  DISALLOW_COPY_AND_ASSIGN(WavetableOscillator);
};
  
}  // namespace plaits

#endif  // PLAITS_DSP_OSCILLATOR_WAVETABLE_OSCILLATOR_H_
