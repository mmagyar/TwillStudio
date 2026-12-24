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
// 2 variable shape oscillators with sync, FM and crossfading.

#include "plaits/dsp/engine/virtual_analog_engine.h"
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

#include <algorithm>

#include "stmlib/dsp/parameter_interpolator.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void VirtualAnalogEngine::Init(BufferAllocator* allocator) {
  primary_.Init();
  auxiliary_.Init();
  auxiliary_.set_master_phase(0.25f);
  sync_.Init();
  variable_saw_.Init();
  
  auxiliary_amount_ = 0.0f;
  xmod_amount_ = 0.0f;
  
  temp_buffer_ = allocator->Allocate<float>(kMaxBlockSize);
}

void VirtualAnalogEngine::Reset() {
  
}

const float intervals[5] = {
  0.0f, 7.01f, 12.01f, 19.01f, 24.01f
};

inline float Squash(float x) {
  return x * x * (3.0f - 2.0f * x);
}

float VirtualAnalogEngine::ComputeDetuning(float detune) const {
  detune = 2.05f * detune - 1.025f;
  CONSTRAIN(detune, -1.0f, 1.0f);
  
  float sign = detune < 0.0f ? -1.0f : 1.0f;
  detune = detune * sign * 3.9999f;
  MAKE_INTEGRAL_FRACTIONAL(detune);
  
  float a = intervals[detune_integral];
  float b = intervals[detune_integral + 1];
  return (a + (b - a) * Squash(Squash(detune_fractional))) * sign;
}

void VirtualAnalogEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {

#if VA_VARIANT == 0
  
  // 1 = variable waveshape controlled by TIMBRE.
  // 2 = variable waveshape controlled by MORPH, detuned by HARMONICS.
  // OUT = 1 + 2.
  // AUX = 1 + sync 2.
  const float auxiliary_detune = ComputeDetuning(parameters.harmonics);
  const float primary_f = NoteToFrequency(parameters.note);
  const float auxiliary_f = NoteToFrequency(parameters.note + auxiliary_detune);
  const float sync_f = NoteToFrequency(
      parameters.note + parameters.harmonics * 48.0f);

  float shape_1 = parameters.timbre * 1.5f;
  CONSTRAIN(shape_1, 0.0f, 1.0f);

  float pw_1 = 0.5f + (parameters.timbre - 0.66f) * 1.4f;
  CONSTRAIN(pw_1, 0.5f, 0.99f);

  float shape_2 = parameters.morph * 1.5f;
  CONSTRAIN(shape_2, 0.0f, 1.0f);

  float pw_2 = 0.5f + (parameters.morph - 0.66f) * 1.4f;
  CONSTRAIN(pw_2, 0.5f, 0.99f);
  
  primary_.Render(primary_f, pw_1, shape_1, temp_buffer_, size);
  auxiliary_.Render(auxiliary_f, pw_2, shape_2, aux, size);
  for (size_t i = 0; i < size; ++i) {
    out[i] = (aux[i] + temp_buffer_[i]) * 0.5f;
  }
  
  sync_.Render(primary_f, sync_f, pw_2, shape_2, aux, size);
  for (size_t i = 0; i < size; ++i) {
    aux[i] = (aux[i] + temp_buffer_[i]) * 0.5f;
  }

#elif VA_VARIANT == 1
  
  // 1 = variable waveshape controlled by MORPH.
  // 2 = variable waveshape controlled by MORPH.
  // OUT = crossfade between 1 + 2, 1, 1 sync 2 controlled by TIMBRE.
  // AUX = 2.
  
  float auxiliary_amount = max(0.5f - parameters.timbre, 0.0f) * 2.0f;
  auxiliary_amount *= auxiliary_amount * 0.5f;

  const float xmod_amount = max(parameters.timbre - 0.5f, 0.0f) * 2.0f;
  const float squashed_xmod_amount = xmod_amount * (2.0f - xmod_amount);

  const float auxiliary_detune = ComputeDetuning(parameters.harmonics);
  const float primary_f = NoteToFrequency(parameters.note);
  const float auxiliary_f = NoteToFrequency(parameters.note + auxiliary_detune);
  const float sync_f = primary_f * SemitonesToRatio(
      xmod_amount * (auxiliary_detune + 36.0f));

  float shape = parameters.morph * 1.5f;
  CONSTRAIN(shape, 0.0f, 1.0f);

  float pw = 0.5f + (parameters.morph - 0.66f) * 1.4f;
  CONSTRAIN(pw, 0.5f, 0.99f);

  primary_.Render(primary_f, pw, shape, out, size);
  sync_.Render(primary_f, sync_f, pw, shape, aux, size);

  ParameterInterpolator xmod_amount_modulation(
      &xmod_amount_,
      squashed_xmod_amount * (2.0f - squashed_xmod_amount),
      size);
  for (size_t i = 0; i < size; ++i) {
    out[i] += (aux[i] - out[i]) * xmod_amount_modulation.Next();
  }

  auxiliary_.Render(auxiliary_f, pw, shape, aux, size);

  ParameterInterpolator auxiliary_amount_modulation(
      &auxiliary_amount_,
      auxiliary_amount,
      size);
  for (size_t i = 0; i < size; ++i) {
    out[i] += (aux[i] - out[i]) * auxiliary_amount_modulation.Next();
  }
  
#elif VA_VARIANT == 2

  // 1 = variable square controlled by TIMBRE.
  // 2 = variable saw controlled by MORPH.
  // OUT = 1 + 2.
  // AUX = dual variable waveshape controlled by MORPH, self sync by TIMBRE.
  const bool cached = cache_.valid && cache_.note == parameters.note &&
      cache_.harmonics == parameters.harmonics && cache_.timbre == parameters.timbre &&
      cache_.morph == parameters.morph;
  cache_.steady = cached;
  if (!cached) {
    cache_.note = parameters.note;
    cache_.harmonics = parameters.harmonics;
    cache_.timbre = parameters.timbre;
    cache_.morph = parameters.morph;
    cache_.sync_amount = parameters.timbre * parameters.timbre;
    cache_.auxiliary_detune = ComputeDetuning(parameters.harmonics);
    cache_.primary_f = NoteToFrequency(parameters.note);
    cache_.auxiliary_f = NoteToFrequency(parameters.note + cache_.auxiliary_detune);
    cache_.primary_sync_f = NoteToFrequency(
        parameters.note + cache_.sync_amount * 48.0f);
    cache_.auxiliary_sync_f = NoteToFrequency(
        parameters.note + cache_.auxiliary_detune + cache_.sync_amount * 48.0f);
    float shape = parameters.morph * 1.5f;
    CONSTRAIN(shape, 0.0f, 1.0f);
    cache_.shape = shape;
    float pw = 0.5f + (parameters.morph - 0.66f) * 1.46f;
    CONSTRAIN(pw, 0.5f, 0.995f);
    cache_.pw = pw;
    float square_pw = 1.3f * parameters.timbre - 0.15f;
    CONSTRAIN(square_pw, 0.005f, 0.5f);
    cache_.square_pw = square_pw;
    cache_.square_sync_ratio = parameters.timbre < 0.5f
        ? 0.0f
        : (parameters.timbre - 0.5f) * (parameters.timbre - 0.5f) * 4.0f * 48.0f;
    const float square_gain = min(parameters.timbre * 8.0f, 1.0f);
    cache_.square_gain = square_gain;
    float saw_pw = parameters.morph < 0.5f
        ? parameters.morph + 0.5f
        : 1.0f - (parameters.morph - 0.5f) * 2.0f;
    saw_pw *= 1.1f;
    CONSTRAIN(saw_pw, 0.005f, 1.0f);
    cache_.saw_pw = saw_pw;
    float saw_shape = 10.0f - 21.0f * parameters.morph;
    CONSTRAIN(saw_shape, 0.0f, 1.0f);
    cache_.saw_shape = saw_shape;
    float saw_gain = 8.0f * (1.0f - parameters.morph);
    CONSTRAIN(saw_gain, 0.02f, 1.0f);
    cache_.saw_gain = saw_gain;
    cache_.square_sync_f = NoteToFrequency(
        parameters.note + cache_.square_sync_ratio);
    const float norm = 1.0f / (std::max(square_gain, saw_gain));
    cache_.square_gain_scaled = square_gain * 0.3f * norm;
    cache_.saw_gain_scaled = saw_gain * 0.5f * norm;
    cache_.valid = true;
  }
  const float auxiliary_detune = cache_.auxiliary_detune;
  const float primary_f = cache_.primary_f;
  const float auxiliary_f = cache_.auxiliary_f;
  const float primary_sync_f = cache_.primary_sync_f;
  const float auxiliary_sync_f = cache_.auxiliary_sync_f;
  const float shape = cache_.shape;
  const float pw = cache_.pw;

  // Render monster sync to AUX.
  size_t i = 0;
  if (aux) {
    primary_.Render(primary_f, primary_sync_f, pw, shape, out, size);
    auxiliary_.Render(auxiliary_f, auxiliary_sync_f, pw, shape, aux, size);
#ifdef TWILL_VITA_NEON
    for (; i + 4 <= size; i += 4) {
      auto difference = vsubq_f32(vld1q_f32(aux + i), vld1q_f32(out + i));
      vst1q_f32(aux + i, vmulq_n_f32(difference, 0.5f));
    }
#endif
    for (; i < size; ++i) aux[i] = (aux[i] - out[i]) * 0.5f;
  }

  // Render double varishape to OUT.
  const float square_pw = cache_.square_pw;
  const float square_sync_f = cache_.square_sync_f;
  const float saw_pw = cache_.saw_pw;
  const float saw_shape = cache_.saw_shape;

  sync_.Render(
      primary_f, square_sync_f, square_pw, 1.0f, temp_buffer_, size);
  variable_saw_.Render(auxiliary_f, saw_pw, saw_shape, out, size);

  ParameterInterpolator square_gain_modulation(
      &auxiliary_amount_,
      cache_.square_gain_scaled,
      size);

  ParameterInterpolator saw_gain_modulation(
      &xmod_amount_,
      cache_.saw_gain_scaled,
      size);

  i = 0;
#ifdef TWILL_VITA_NEON
  for (; i + 4 <= size; i += 4) {
    float32x4_t saw, square;
    for (int k = 0; k < 4; ++k) {
      saw[k] = saw_gain_modulation.Next();
      square[k] = square_gain_modulation.Next();
    }
    auto mix = vmlaq_f32(vmulq_f32(vld1q_f32(out + i), saw), square, vld1q_f32(temp_buffer_ + i));
    vst1q_f32(out + i, mix);
  }
#endif
  for (; i < size; ++i) {
    out[i] = out[i] * saw_gain_modulation.Next() +
        square_gain_modulation.Next() * temp_buffer_[i];
  }

#endif  // VA_VARIANT values

}

#ifdef TWILL_VITA_NEON
bool VirtualAnalogEngine::Run(const EngineParameters& p, float* out, int size) {
  constexpr int kLongestRun = 96;
  if (size > kLongestRun || !cache_.valid || !cache_.steady || cache_.note != p.note ||
      cache_.harmonics != p.harmonics || cache_.timbre != p.timbre || cache_.morph != p.morph)
    return false;
  float square[kLongestRun];
  sync_.Render(cache_.primary_f, cache_.square_sync_f, cache_.square_pw, 1.0f, square, size);
  variable_saw_.Render(cache_.auxiliary_f, cache_.saw_pw, cache_.saw_shape, out, size);
  const float32x2_t gains = {cache_.saw_gain_scaled, cache_.square_gain_scaled};
  for (int i = 0; i < size; i += 4) {
    float32x4_t a = vmulq_lane_f32(vld1q_f32(out + i), gains, 0);
    asm("" : "+w"(a));
    vst1q_f32(out + i, vaddq_f32(a, vmulq_lane_f32(vld1q_f32(square + i), gains, 1)));
  }
  return true;
}
#endif

}  // namespace plaits
