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
#include <cstddef>
#include <type_traits>
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

namespace plaits {

using namespace std;
using namespace stmlib;

void StringEngine::Init(BufferAllocator* allocator) {
  temp_buffer_ = allocator->Allocate<float>(kMaxBlockSize);
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Init(allocator);
    f0_[i] = 0.01f;
    stale_[i] = false;
  }
  active_string_ = kNumStrings - 1;
  last_note_ = 0.0f;
  f0_delay_.Init(allocator->Allocate<float>(16));
}

void StringEngine::Reset() {
  f0_delay_.Reset();
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Reset();
    stale_[i] = false;
  }
}

void StringEngine::Silence() {
  if (all_of(voice_, voice_ + kNumStrings, [](const StringVoice& v) { return v.unexcited_; })) return;
  for (int i = 0; i < kNumStrings; ++i) {
    voice_[i].Silence();
    f0_[i] = 0.0f;
    stale_[i] = true;
  }
  active_string_ = kNumStrings - 1;
}

#ifdef TWILL_VITA_NEON
struct StringTape {
  static constexpr int kMirror = 12;

  float* line;
  int mask, write, delay;

  const float* Read() const { return line + ((write + delay) & mask) - 3; }
  float Older() const { return line[(write + delay + 1) & mask]; }
  bool AtEdge() const { return write < 3 || write > mask - kMirror; }
  void Advance() { write = (write - 4) & mask; }
  void Mirror() {
    for (int i = write - 3; i <= write; ++i) {
      if (i < 0) line[i + mask + 1] = line[i];
      if (i > mask - kMirror) line[i - mask - 1] = line[i];
    }
  }
};

static inline float32x4_t Product(float32x4_t a, float32x2_t pair, int lane) {
  float32x4_t product = lane ? vmulq_lane_f32(a, pair, 1) : vmulq_lane_f32(a, pair, 0);
  asm("" : "+w"(product));
  return product;
}

static inline float32x2_t Product(float32x2_t a, float32x2_t b) {
  float32x2_t product = vmul_f32(a, b);
  asm("" : "+w"(product));
  return product;
}

struct SteadyString {
  String* string;
  StringTape tape, stretch;
  float32x2_t shape;
};

template <int count>
__attribute__((noinline)) void StringEngine::RunSteady(SteadyString* strings, const float (*input)[kRunBlocks * 12],
                                                       float* out, int size, bool add) {
  float32x4_t older[count], previous[count];
  float32x2_t level, band, low, g, h, r;
  for (int k = 0; k < 2; ++k) {
    String& s = *strings[k < count ? k : 0].string;
    if (k < count) {
      older[k] = vdupq_n_f32(strings[k].tape.Older());
      previous[k] = vdupq_n_f32(s.dc_blocker_.last_input());
    }
    level[k] = s.dc_blocker_.last_output();
    band[k] = s.iir_damping_filter_.band_state();
    low[k] = 0.5f * s.iir_damping_filter_.low_state();
    g[k] = s.iir_damping_filter_.g();
    r[k] = s.iir_damping_filter_.r();
    h[k] = s.iir_damping_filter_.h();
  }
  const float32x2_t one = vdup_n_f32(1.0f), pole = vdup_n_f32(1.0f - 20.0f / kSampleRate);
  const float32x2_t gh = vmul_f32(g, h), keep = vsub_f32(one, vmul_f32(gh, vadd_f32(r, g)));
  const float32x2_t band_band = vsub_f32(vadd_f32(keep, keep), one), band_low = vmul_n_f32(gh, 4.0f);
  const float32x2_t band_in = vadd_f32(gh, gh), low_band = vmul_f32(g, keep), low_in = vmul_f32(g, gh);
  const float32x2_t low_low = vsub_f32(one, vadd_f32(low_in, low_in));
  StringTape tape[count], stretch[count];
  for (int k = 0; k < count; ++k) tape[k] = strings[k].tape, stretch[k] = strings[k].stretch;
  float32x4x2_t rows;
  for (int at = 0; at < size; at += 4) {
    float32x4_t newer[count], read[count], bend[count], write[count], sum[count];
    bool edge = false;
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) {
      newer[k] = vld1q_f32(tape[k].Read());
      read[k] = vld1q_f32(stretch[k].Read());
      edge |= tape[k].AtEdge() | stretch[k].AtEdge();
    }
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) {
      bend[k] = Product(vsubq_f32(vextq_f32(newer[k], older[k], 1), newer[k]), strings[k].shape, 0);
      write[k] = Product(read[k], strings[k].shape, 1);
      older[k] = newer[k];
    }
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) write[k] = vaddq_f32(vaddq_f32(write[k], newer[k]), bend[k]);
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) sum[k] = vsubq_f32(read[k], Product(write[k], strings[k].shape, 1));
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) vst1q_f32(stretch[k].line + stretch[k].write - 3, write[k]);
    if (input) {
      for (int k = 0; k < count; ++k) {
        const float32x4_t in = vrev64q_f32(vld1q_f32(input[k] + at));
        sum[k] = vaddq_f32(sum[k], vcombine_f32(vget_high_f32(in), vget_low_f32(in)));
      }
    }
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) {
      rows.val[k] = vsubq_f32(sum[k], vextq_f32(sum[k], previous[k], 1));
      previous[k] = sum[k];
    }
    if (count == 1) rows.val[1] = rows.val[0];
    rows = vzipq_f32(rows.val[0], rows.val[1]);
    float32x2_t frames[4] = {vget_low_f32(rows.val[0]), vget_high_f32(rows.val[0]), vget_low_f32(rows.val[1]),
                             vget_high_f32(rows.val[1])};
#pragma GCC unroll 4
    for (int j = 3; j >= 0; --j) {
      level = vadd_f32(frames[j], Product(level, pole));
      const float32x2_t band_a = Product(band_band, band), band_b = Product(band_low, low);
      const float32x2_t low_a = Product(low_band, band), low_b = Product(low_low, low);
      const float32x2_t band_c = Product(band_in, level), low_c = Product(low_in, level);
      const float32x2_t before = low;
      band = vadd_f32(vsub_f32(band_a, band_b), band_c);
      low = vadd_f32(vadd_f32(low_a, low_b), low_c);
      frames[j] = vadd_f32(before, low);
    }
    rows = vuzpq_f32(vcombine_f32(frames[0], frames[1]), vcombine_f32(frames[2], frames[3]));
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) vst1q_f32(tape[k].line + tape[k].write - 3, rows.val[k]);
    float32x4_t mixed = count == 2 ? vaddq_f32(rows.val[0], rows.val[1]) : rows.val[0];
    mixed = vrev64q_f32(mixed);
    mixed = vcombine_f32(vget_high_f32(mixed), vget_low_f32(mixed));
    vst1q_f32(out + at, add ? vaddq_f32(mixed, vld1q_f32(out + at)) : mixed);
    if (__builtin_expect(edge, 0)) {
      for (int k = 0; k < count; ++k) tape[k].Mirror(), stretch[k].Mirror();
    }
#pragma GCC unroll 2
    for (int k = 0; k < count; ++k) tape[k].Advance(), stretch[k].Advance();
  }
  for (int k = 0; k < count; ++k) {
    String& s = *strings[k].string;
    s.string_.write_ptr_ = static_cast<size_t>(tape[k].write);
    s.stretch_.write_ptr_ = static_cast<size_t>(stretch[k].write);
    s.src_phase_ = 1.0f;
    s.dc_blocker_.last_input() = vgetq_lane_f32(previous[k], 0);
    s.dc_blocker_.last_output() = level[k];
    s.iir_damping_filter_.band_state() = band[k];
    s.iir_damping_filter_.low_state() = 2.0f * low[k];
    s.out_sample_[0] = vgetq_lane_f32(rows.val[k], 0);
    s.out_sample_[1] = vgetq_lane_f32(rows.val[k], 1);
  }
}

bool StringEngine::Steady(const EngineParameters& p, float* out, int blocks) {
  static_assert(kNumStrings == 3 && kBlockSize == 12);
  if (!p.random || p.trigger & (TRIGGER_UNPATCHED | TRIGGER_RISING_EDGE) || p.harmonics <= 0.26f)
    return false;
  if (last_note_ != p.note) return false;
  float brightness = p.timbre * p.timbre;
  brightness += 0.25f * p.accent * (1.0f - brightness);
  float damping = p.morph + 0.25f * p.accent * (1.0f - p.morph);
  float amount = (p.harmonics - 0.26f) * 1.35135f;
  SteadyString strings[kNumStrings];
  float input[kNumStrings][kRunBlocks * 12];
  int count = 0;
  bool excited = false;
  for (int k = 0; k < kNumStrings; ++k) {
    auto& v = voice_[k];
    auto& s = v.string_;
    if (Silent(k)) continue;
    if (v.remaining_noise_samples_ || !s.prepared_ || s.last_f0_ != f0_[k] || s.last_amount_ != amount ||
        s.last_brightness_ != brightness || s.last_damping_ != damping || s.src_ratio_ != 1.0f ||
        s.noise_amount_ != 0 || s.delay_ + (s.target_delay_ - s.delay_) / 12.0f != s.delay_)
      return false;
    float d = s.delay_ * s.stretch_point_;
    float main = s.delay_ - d * (0.408f - s.stretch_point_ * 0.308f) * s.stretch_correction_;
    if (d < 4.0f || main < 4.0f) return false;
    const int whole = static_cast<int>(main);
    strings[count++] = {&s,
                        {s.string_.line_, kDelayLineSize - 1, static_cast<int>(s.string_.write_ptr_), whole},
                        {s.stretch_.line_, kDelayLineSize / 4 - 1, static_cast<int>(s.stretch_.write_ptr_),
                         static_cast<int>(d)},
                        float32x2_t{main - static_cast<float>(whole), s.ap_gain_}};
    excited |= !v.unexcited_ && !v.excitation_filter_.Silent();
  }
  const int size = blocks * 12;
  if (excited) {
    int row = 0;
    for (int k = 0; k < kNumStrings; ++k) {
      if (Silent(k)) continue;
      if (voice_[k].unexcited_) fill_n(input[row], size, 0.0f);
      else voice_[k].excitation_filter_.LowPassSilence(input[row], size);
      ++row;
    }
  }
  const auto* in = excited ? input : nullptr;
  if (count == 0) fill_n(out, size, 0.0f);
  else if (count == 1) RunSteady<1>(strings, in, out, size, false);
  else RunSteady<2>(strings, in, out, size, false);
  if (count == 3) RunSteady<1>(strings + 2, excited ? input + 2 : nullptr, out, size, true);
  uint32_t random_state = *p.random;
  for (int i = 0; i < count * blocks; ++i) random_state = random_state * 0xaf4fd9b1u + 0xbcd1195cu;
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
  for (int k = 0; k < kNumStrings; ++k) {
    if (Silent(k)) continue;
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
    if (d < 4.0f || m < 4.0f) return 8;
  }
  return 0;
}

bool StringEngine::Run(const EngineParameters& p, float* out, int blocks) {
  if (blocks < 1 || blocks > kRunBlocks) return false;
  if (!Steady(p, out, blocks)) return false;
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
    f0_[active_string_] = voice_[active_string_].unexcited_ ? 0.0f : f0_delay_.Read(ScaleLength(14));
    active_string_ = (active_string_ + 1) % kNumStrings;
    if (stale_[active_string_]) voice_[active_string_].Reset();
    stale_[active_string_] = false;
  }
  
  const float f0 = NoteToFrequency(parameters.note);
  f0_[active_string_] = stale_[active_string_] ? 0.0f : f0;
  last_note_ = parameters.note;
  f0_delay_.Write(f0);
  
#ifdef TWILL_VITA_NEON
  if (!aux && size == kBlockSize && Steady(parameters, out, 1)) return;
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
