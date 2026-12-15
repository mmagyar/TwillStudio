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
// Three voices of string synthesis.

#include "plaits/dsp/engine/string_engine.h"
#include "stmlib/utils/random.h"

#include <algorithm>

namespace plaits {

using namespace std;
using namespace stmlib;

void StringEngine::Init(BufferAllocator* allocator) {
  temp_buffer_ = allocator->Allocate<float>(kMaxBlockSize);
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Init(allocator);
    f0_[i] = 0.01f;
  }
  active_string_ = kNumStrings - 1;
  last_note_ = 0.0f;
  f0_delay_.Init(allocator->Allocate<float>(16));
}

void StringEngine::Reset() {
  f0_delay_.Reset();
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Reset();
  }
}

#ifdef TWILL_VITA_NEON
template <int count>
bool StringEngine::Steady(const EngineParameters& p, float* out, int blocks) {
  static_assert(kNumStrings == 3 && kBlockSize == 12);
  if (!p.random || p.trigger & (TRIGGER_UNPATCHED | TRIGGER_RISING_EDGE) || p.harmonics <= 0.26f)
    return false;
  if (last_note_ != p.note) return false;
  float brightness = p.timbre * p.timbre;
  brightness += 0.25f * p.accent * (1.0f - brightness);
  float damping = p.morph + 0.25f * p.accent * (1.0f - p.morph);
  float amount = (p.harmonics - 0.26f) * 1.35135f;
  float delay_frac[count];
  int delay_integral[count];
  unsigned ap_delay[count];
  for (int k = 0; k < count; ++k) {
    auto& v = voice_[k];
    auto& s = v.string_;
    if (v.remaining_noise_samples_ || !s.prepared_ || s.last_f0_ != f0_[k] || s.last_amount_ != amount ||
        s.last_brightness_ != brightness || s.last_damping_ != damping || s.src_ratio_ != 1.0f ||
        s.noise_amount_ != 0 || s.delay_ + (s.target_delay_ - s.delay_) / 12.0f != s.delay_)
      return false;
    float d = s.delay_ * s.stretch_point_;
    float main = s.delay_ - d * (0.408f - s.stretch_point_ * 0.308f) * s.stretch_correction_;
    if (d < 4 || main < 4) return false;
    int main_integral = static_cast<int32_t>(main);
    delay_integral[k] = main_integral;
    delay_frac[k] = main - static_cast<float>(main_integral);
    ap_delay[k] = static_cast<unsigned>(static_cast<int>(d));
  }
  float input[count][kRunBlocks * 12];
  for (int k = 0; k < count; ++k) {
    if (voice_[k].unexcited_)
      std::fill(input[k], input[k] + blocks * 12, 0.0f);
    else
      voice_[k].excitation_filter_.LowPassSilence(input[k], blocks * 12);
  }
  if constexpr (count == 2) std::fill_n(temp_buffer_, 12, 0.0f);
  else std::copy_n(input[2] + (blocks - 1) * 12, 12, temp_buffer_);
  std::fill_n(out, blocks * 12, 0.0f);
  const uint32_t initial_random = *p.random;
  const uint32_t lane_random[3] = {
      initial_random,
      initial_random * 0xaf4fd9b1u + 0xbcd1195cu,
      initial_random * 0x125b8c61u + 0x3f469df8u,
  };
  constexpr uint32_t grid_step_a = count == 3 ? 0xec394811u : 0x125b8c61u;
  constexpr uint32_t grid_step_b = count == 3 ? 0xa01389d4u : 0x3f469df8u;
  const float y_coeff = 1.0f - 20.0f / kSampleRate;
#pragma GCC unroll 1
  for (int k = 0; k < count; ++k) {
    auto& s = voice_[k].string_;
    float* const line = s.string_.line_;
    float* const sline = s.stretch_.line_;
    unsigned wp = static_cast<unsigned>(s.string_.write_ptr_);
    unsigned swp = static_cast<unsigned>(s.stretch_.write_ptr_);
    const float ap_gain = s.ap_gain_;
    const float noise_coeff = s.noise_filter_;
    const unsigned ap = ap_delay[k];
    const unsigned delay_int = static_cast<unsigned>(delay_integral[k]);
    const float frac = delay_frac[k];
    float x = s.dc_blocker_.last_input();
    float y = s.dc_blocker_.last_output();
    float band = s.iir_damping_filter_.band_state();
    float low = s.iir_damping_filter_.low_state();
    const float g = s.iir_damping_filter_.g();
    const float h = s.iir_damping_filter_.h();
    const float r = s.iir_damping_filter_.r();
    float noise = s.dispersion_noise_;
    float last = s.out_sample_[0];
    float prev = last;
    const float* in = input[k];
    uint32_t grid_state = lane_random[k];
    for (int b = 0; b < blocks; ++b) {
      uint32_t rng = grid_state;
      for (int j = 0; j < 12; ++j) {
        rng = rng * 1664525u + 1013904223u;
        float raw = static_cast<float>(rng) / 4294967296.0f - 0.5f;
        noise = noise + (raw - noise) * noise_coeff;
        unsigned ia = (wp + delay_int) & 1023u;
        float a = line[ia];
        float bb = line[(ia + 1u) & 1023u];
        float sample = a + (bb - a) * frac;
        unsigned is = (swp + ap) & 255u;
        float read = sline[is];
        float write = sample + ap_gain * read;
        sline[swp] = write;
        swp = (swp - 1u) & 255u;
        float tap = -write * ap_gain + read;
        float nv = tap + in[b * 12 + j];
        if (nv > 20.0f) nv = 20.0f;
        if (nv < -20.0f) nv = -20.0f;
        float ny = (y * y_coeff + nv) - x;
        x = nv;
        y = ny;
        float hp = (y - r * band - g * band - low) * h;
        float bp = g * hp + band;
        band = g * hp + bp;
        prev = last;
        last = g * bp + low;
        low = g * bp + last;
        line[wp] = last;
        wp = (wp - 1u) & 1023u;
        float z = prev + (last - prev);
        out[b * 12 + j] = out[b * 12 + j] + z;
      }
      grid_state = grid_state * grid_step_a + grid_step_b;
    }
    s.string_.write_ptr_ = wp;
    s.stretch_.write_ptr_ = swp;
    s.dispersion_noise_ = noise;
    s.src_phase_ = 1;
    s.dc_blocker_.last_input() = x;
    s.dc_blocker_.last_output() = y;
    s.iir_damping_filter_.band_state() = band;
    s.iir_damping_filter_.low_state() = low;
    s.out_sample_[0] = last;
    s.out_sample_[1] = prev;
  }
  if constexpr (count == 2) {
    for (int i = 0; i < blocks * 12; ++i) out[i] = out[i] + 0.0f;
  }
  uint32_t random_state = initial_random;
  for (int b = 0; b < blocks; ++b) random_state = random_state * grid_step_a + grid_step_b;
  *p.random = random_state;
  return true;
}

int StringEngine::RejectReason(const EngineParameters& p) const {
  if (!p.random || p.trigger & (TRIGGER_UNPATCHED | TRIGGER_RISING_EDGE) || p.harmonics <= 0.26f)
    return 1;
  if (last_note_ != p.note) return 4;
  float brightness = p.timbre * p.timbre;
  brightness += 0.25f * p.accent * (1.0f - brightness);
  float damping = p.morph + 0.25f * p.accent * (1.0f - p.morph);
  float amount = (p.harmonics - 0.26f) * 1.35135f;
  int count = (f0_[2] == 0 && voice_[2].unexcited_) ? 2 : 3;
  for (int k = 0; k < count; ++k) {
    auto& v = voice_[k];
    auto& s = v.string_;
    if (v.remaining_noise_samples_) return 2;
    if (!s.prepared_) return 3;
    if (s.last_f0_ != f0_[k] || s.last_amount_ != amount ||
        s.last_brightness_ != brightness || s.last_damping_ != damping) return 4;
    if (s.src_ratio_ != 1.0f) return 5;
    if (s.noise_amount_ != 0) return 6;
    if (s.delay_ + (s.target_delay_ - s.delay_) / 12.0f != s.delay_) return 7;
    float d = s.delay_ * s.stretch_point_;
    float m = s.delay_ - d * (0.408f - s.stretch_point_ * 0.308f) * s.stretch_correction_;
    if (d < 4 || m < 4) return 8;
  }
  return 0;
}

bool StringEngine::Run(const EngineParameters& p, float* out, int blocks) {
  if (blocks < 1 || blocks > kRunBlocks) return false;
  if (f0_[2] == 0 && voice_[2].unexcited_) {
    if (!Steady<2>(p, out, blocks)) return false;
  } else if (!Steady<3>(p, out, blocks)) {
    return false;
  }
  for (int i = 0; i < blocks; ++i) f0_delay_.Write(f0_[active_string_]);
  return true;
}
#endif

void StringEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  if (parameters.trigger & TRIGGER_RISING_EDGE) {
    // 8 in original firmware version.
    // 05.01.18: mic.w: problem with microbrute.
    f0_[active_string_] = f0_delay_.Read(14);
    active_string_ = (active_string_ + 1) % kNumStrings;
  }
  
  const float f0 = NoteToFrequency(parameters.note);
  f0_[active_string_] = f0;
  last_note_ = parameters.note;
  f0_delay_.Write(f0);
  
#ifdef TWILL_VITA_NEON
  if (!aux && size == kBlockSize && Steady<3>(parameters, out, 1)) return;
#endif
  fill(&out[0], &out[size], 0.0f);
  if (aux) fill(aux, aux + size, 0.0f);
  
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Render(
        parameters.trigger & TRIGGER_UNPATCHED && i == active_string_,
        parameters.trigger & TRIGGER_RISING_EDGE && i == active_string_,
        parameters.accent,
        f0_[i],
        parameters.harmonics,
        parameters.timbre * parameters.timbre,
        parameters.morph,
        temp_buffer_,
        out,
        aux,
        size, parameters.random);
  }
}

}  // namespace plaits
