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
  f0_delay_.Init(allocator->Allocate<float>(16));
}

void StringEngine::Reset() {
  f0_delay_.Reset();
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Reset();
  }
}

#ifdef TWILL_VITA_NEON
template <int blocks, int count>
bool StringEngine::Steady(const EngineParameters& p, float* out) {
  static_assert(kNumStrings == 3 && kBlockSize == 12);
  if (!p.random || p.trigger & (TRIGGER_UNPATCHED | TRIGGER_RISING_EDGE) || p.harmonics <= 0.26f)
    return false;
  float brightness = p.timbre * p.timbre;
  brightness += 0.25f * p.accent * (1.0f - brightness);
  float damping = p.morph + 0.25f * p.accent * (1.0f - p.morph);
  float amount = (p.harmonics - 0.26f) * 1.35135f;
  float main[3];
  int ap[3];
  for (int k = 0; k < count; ++k) {
    auto& v = voice_[k];
    auto& s = v.string_;
    if (v.remaining_noise_samples_ || !s.prepared_ || s.last_f0_ != f0_[k] || s.last_amount_ != amount ||
        s.last_brightness_ != brightness || s.last_damping_ != damping || s.src_ratio_ != 1.0f ||
        s.noise_amount_ != 0 || s.delay_ + (s.target_delay_ - s.delay_) / 12.0f != s.delay_)
      return false;
    float d = s.delay_ * s.stretch_point_;
    main[k] = s.delay_ - d * (0.408f - s.stretch_point_ * 0.308f) * s.stretch_correction_;
    if (d < 4 || main[k] < 4) return false;
    ap[k] = int(d);
  }
  float input[count][blocks * 12];
  for (int k = 0; k < count; ++k) {
    if (voice_[k].unexcited_)
      std::fill(input[k], input[k] + blocks * 12, 0.0f);
    else
      voice_[k].excitation_filter_.LowPassSilence(input[k], blocks * 12);
  }
  if constexpr (count == 2) std::fill_n(temp_buffer_, 12, 0.0f);
  else std::copy_n(input[2] + (blocks - 1) * 12, 12, temp_buffer_);
  auto gather = [&](auto fn) {
    return float32x4_t{fn(voice_[0].string_), fn(voice_[1].string_), count == 3 ? fn(voice_[2].string_) : 0.0f, 0};
  };
  auto x = gather([](String& s) { return s.dc_blocker_.last_input(); });
  auto y = gather([](String& s) { return s.dc_blocker_.last_output(); });
  auto band = gather([](String& s) { return s.iir_damping_filter_.band_state(); });
  auto low = gather([](String& s) { return s.iir_damping_filter_.low_state(); });
  auto g = gather([](String& s) { return s.iir_damping_filter_.g(); });
  auto h = gather([](String& s) { return s.iir_damping_filter_.h(); });
  auto r = gather([](String& s) { return s.iir_damping_filter_.r(); });
  auto noise = gather([](String& s) { return s.dispersion_noise_; });
  auto coeff = gather([](String& s) { return s.noise_filter_; });
  auto last = gather([](String& s) { return s.out_sample_[0]; });
  auto prev = last;
  for (int b = 0; b < blocks; ++b) {
    auto rng = Random::ParallelSeeds<kBlockSize>(*p.random);
    for (int j = 0; j < 12; ++j) {
      auto raw = vsubq_f32(Random::ParallelFloat(rng), vdupq_n_f32(0.5f));
      noise = vmlaq_f32(noise, vsubq_f32(raw, noise), coeff);
      auto tap = [&](int k) {
        auto& s = voice_[k].string_;
        return s.stretch_.Allpass(s.string_.Read(main[k]), ap[k], s.ap_gain_) + input[k][b * 12 + j];
      };
      float32x4_t next = {tap(0), tap(1), count == 3 ? tap(2) : 0.0f, 0};
      next = vmaxq_f32(vdupq_n_f32(-20), vminq_f32(next, vdupq_n_f32(20)));
      y = vsubq_f32(vaddq_f32(vmulq_n_f32(y, 1.0f - 20.0f / kSampleRate), next), x);
      x = next;
      auto hp = (y - r * band - g * band - low) * h;
      auto bp = g * hp + band;
      band = g * hp + bp;
      prev = last;
      last = g * bp + low;
      low = g * bp + last;
      for (int k = 0; k < count; ++k) voice_[k].string_.string_.Write(last[k]);
      auto z = prev + (last - prev);
      out[b * 12 + j] = (0.0f + z[0]) + z[1] + (count == 3 ? z[2] : 0.0f);
    }
    *p.random = rng[count - 1];
  }
  for (int k = 0; k < count; ++k) {
    auto& s = voice_[k].string_;
    s.dispersion_noise_ = noise[k];
    s.src_phase_ = 1;
    s.dc_blocker_.last_input() = x[k];
    s.dc_blocker_.last_output() = y[k];
    s.iir_damping_filter_.band_state() = band[k];
    s.iir_damping_filter_.low_state() = low[k];
    s.out_sample_[0] = last[k];
    s.out_sample_[1] = prev[k];
  }
  return true;
}

bool StringEngine::Run(const EngineParameters& p, float* out) {
  if (f0_[2] == 0 && voice_[2].unexcited_) {
    if (!Steady<kRunBlocks, 2>(p, out)) return false;
  } else if (!Steady<kRunBlocks, 3>(p, out)) {
    return false;
  }
  for (int i = 0; i < kRunBlocks; ++i) f0_delay_.Write(f0_[active_string_]);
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
  f0_delay_.Write(f0);
  
#ifdef TWILL_VITA_NEON
  if (!aux && size == kBlockSize && Steady<1, 3>(parameters, out)) return;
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
