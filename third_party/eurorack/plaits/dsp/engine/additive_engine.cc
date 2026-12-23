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
// Additive synthesis with 32 partials.

#include "plaits/dsp/engine/additive_engine.h"

#include <algorithm>
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

#include "stmlib/dsp/cosine_oscillator.h"
#include "plaits/dsp/oscillator/sine_oscillator.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void AdditiveEngine::Init(BufferAllocator* allocator) {
  amplitudes_ = allocator->Allocate<float>(kNumHarmonics);
  for (int i = 0; i < kNumHarmonicOscillators; ++i) {
    harmonic_oscillator_[i].Init();
  }
}

void AdditiveEngine::Reset() {
  fill(
      &amplitudes_[0],
      &amplitudes_[kNumHarmonics],
      0.0f);
}

const int integer_harmonics[24] = {
  0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
  16, 17, 18, 19, 20, 21, 22, 23
};

void AdditiveEngine::UpdateAmplitudes(
    float centroid,
    float slope,
    float bumps,
    float* amplitudes,
    const int* harmonic_indices,
    size_t num_harmonics) {
  const float n = (static_cast<float>(num_harmonics) - 1.0f);
  const float margin = (1.0f / slope - 1.0f) / (1.0f + bumps);
  const float center = centroid * (n + margin) - 0.5f * margin;

  float sum = 0.001f;

#ifdef TWILL_VITA_NEON
  if (harmonic_indices == integer_harmonics) {
    const float32x4_t one = vdupq_n_f32(1.0f);
    const float coefficient = ScaleCoefficient(0.001f);
    float32x4_t index = {0.0f, 1.0f, 2.0f, 3.0f};
    float32x4_t total = vdupq_n_f32(0.0f);
    for (size_t i = 0; i < num_harmonics; i += 4) {
      const float32x4_t order = vmulq_n_f32(vabsq_f32(vsubq_f32(index, vdupq_n_f32(center))), slope);
      float32x4_t gain = vsubq_f32(one, order);
      gain = vaddq_f32(gain, vabsq_f32(gain));
      gain = vmulq_f32(gain, gain);
      const float32x4_t turns = vmlaq_n_f32(vdupq_n_f32(0.25f), order, bumps);
      gain = vmulq_f32(gain, vaddq_f32(one, SineOfPositive(turns)));
      gain = vmulq_f32(gain, gain);
      gain = vmulq_f32(gain, gain);
      float32x4_t level = vld1q_f32(amplitudes + i);
      level = vmlaq_n_f32(level, vsubq_f32(gain, level), coefficient);
      vst1q_f32(amplitudes + i, level);
      total = vaddq_f32(total, level);
      index = vaddq_f32(index, vdupq_n_f32(4.0f));
    }
    const float32x2_t pair = vadd_f32(vget_low_f32(total), vget_high_f32(total));
    const float scale = 1.0f / (sum + vget_lane_f32(vpadd_f32(pair, pair), 0));
    for (size_t i = 0; i < num_harmonics; i += 4)
      vst1q_f32(amplitudes + i, vmulq_n_f32(vld1q_f32(amplitudes + i), scale));
    return;
  }
#endif

  for (size_t i = 0; i < num_harmonics; ++i) {
    float order = fabsf(static_cast<float>(i) - center) * slope;
    float gain = 1.0f - order;
    gain += fabsf(gain);
    gain *= gain;

    float b = 0.25f + order * bumps;
    float bump_factor = 1.0f + Sine(b);

    gain *= bump_factor;
    gain *= gain;
    gain *= gain;
    
    int j = harmonic_indices[i];
    
    // Warning about the following line: this is not a proper LP filter because
    // of the normalization. But in spite of its strange working, this line
    // turns out to be absolutely essential.
    //
    // I have tried both normalizing the LP-ed spectrum, and LP-ing the
    // normalized spectrum, and both of them cause more annoyances than this
    // "incorrect" solution.
    
    ONE_POLE(amplitudes[j], gain, ScaleCoefficient(0.001f));
    sum += amplitudes[j];
  }

  sum = 1.0f / sum;

  for (size_t i = 0; i < num_harmonics; ++i) {
    amplitudes[harmonic_indices[i]] *= sum;
  }
}

inline float Bump(float x, float centroid, float slope) {
  float d = fabsf(x - centroid);
  float bump = 1.0f - d * slope;
  return bump + fabsf(bump);
}

const int organ_harmonics[8] = {
  0, 1, 2, 3, 5, 7, 9, 11
};

void AdditiveEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  const float f0 = NoteToFrequency(parameters.note);

  const float centroid = parameters.timbre;
  const float raw_bumps = parameters.harmonics;
  const float raw_slope = (1.0f - 0.6f * raw_bumps) * parameters.morph;
  const float slope = 0.01f + 1.99f * raw_slope * raw_slope * raw_slope;
  const float bumps = 16.0f * raw_bumps * raw_bumps;
  UpdateAmplitudes(
      centroid,
      slope,
      bumps,
      &amplitudes_[0],
      integer_harmonics,
      24);
#ifdef TWILL_VITA_NEON
  if (!aux && size == 12) {
    harmonic_oscillator_[0].RenderPair(harmonic_oscillator_[0], harmonic_oscillator_[1], f0, &amplitudes_[0], out);
    return;
  }
#endif
  harmonic_oscillator_[0].Render<1>(f0, &amplitudes_[0], out, size);
  harmonic_oscillator_[1].Render<13>(f0, &amplitudes_[12], out, size);
  if (!aux) return;

  UpdateAmplitudes(
      centroid,
      slope,
      bumps,
      &amplitudes_[24],
      organ_harmonics,
      8);

  harmonic_oscillator_[2].Render<1>(f0, &amplitudes_[24], aux, size);
}

}  // namespace plaits
