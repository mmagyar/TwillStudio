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
  alignas(16) float input[kRunBlocks * 12][4];
  float temp_input[kRunBlocks * 12];
  for (int k = 0; k < count; ++k) {
    if (voice_[k].unexcited_)
      std::fill(temp_input, temp_input + blocks * 12, 0.0f);
    else
      voice_[k].excitation_filter_.LowPassSilence(temp_input, blocks * 12);
    for (int i = 0; i < blocks * 12; ++i) input[i][k] = temp_input[i];
  }
  if constexpr (count == 2) std::fill_n(temp_buffer_, 12, 0.0f);
  else std::copy_n(temp_input + (blocks - 1) * 12, 12, temp_buffer_);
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

  float x_s[4] = {};
  float y_s[4] = {};
  float band_s[4] = {};
  float low_s[4] = {};
  float noise_s[4] = {};
  float last_s[4] = {};
  float g_s[4] = {};
  float h_s[4] = {};
  float r_s[4] = {};
  float ap_s[4] = {};
  float nc_s[4] = {};
  float frac_s[4] = {};
  float b_s[4] = {};
  float* lines[3] = {};
  float* slines[3] = {};
  unsigned wp_s[3] = {};
  unsigned swp_s[3] = {};
  for (int k = 0; k < count; ++k) {
    auto& st = voice_[k].string_;
    lines[k] = st.string_.line_;
    slines[k] = st.stretch_.line_;
    unsigned wp = static_cast<unsigned>(st.string_.write_ptr_);
    unsigned swp = static_cast<unsigned>(st.stretch_.write_ptr_);
    unsigned rp = (wp + static_cast<unsigned>(delay_integral[k])) & 1023u;
    wp_s[k] = wp;
    swp_s[k] = swp;
    b_s[k] = lines[k][(rp + 1u) & 1023u];
    x_s[k] = st.dc_blocker_.last_input();
    y_s[k] = st.dc_blocker_.last_output();
    band_s[k] = st.iir_damping_filter_.band_state();
    low_s[k] = st.iir_damping_filter_.low_state();
    noise_s[k] = st.dispersion_noise_;
    last_s[k] = st.out_sample_[0];
    g_s[k] = st.iir_damping_filter_.g();
    h_s[k] = st.iir_damping_filter_.h();
    r_s[k] = st.iir_damping_filter_.r();
    ap_s[k] = st.ap_gain_;
    nc_s[k] = st.noise_filter_;
    frac_s[k] = delay_frac[k];
  }
  const uint16x8_t one16 = vdupq_n_u16(1);
  float32x4_t x = vld1q_f32(x_s);
  float32x4_t y = vld1q_f32(y_s);
  float32x4_t band = vld1q_f32(band_s);
  float32x4_t low = vld1q_f32(low_s);
  float32x4_t last = vld1q_f32(last_s);
  float32x4_t vb = vld1q_f32(b_s);
  const float32x4_t g_v = vld1q_f32(g_s);
  const float32x4_t h_v = vld1q_f32(h_s);
  const float32x4_t r_v = vld1q_f32(r_s);
  const float32x4_t ap_v = vld1q_f32(ap_s);
  const float32x4_t frac_v = vld1q_f32(frac_s);
  const float32x4_t ycoeff_v = vdupq_n_f32(y_coeff);
  const float32x4_t high_v = vdupq_n_f32(20.0f);
  const float32x4_t neg_high_v = vdupq_n_f32(-20.0f);
  float* const l0 = lines[0];
  unsigned wp0 = wp_s[0], wp1 = wp_s[1], wp2 = count == 3 ? wp_s[2] : 0u;
  unsigned swp0 = swp_s[0], swp1 = swp_s[1], swp2 = count == 3 ? swp_s[2] : 0u;
  const int di0 = delay_integral[0], di1 = delay_integral[1];
  const int di2 = count == 3 ? delay_integral[2] : 0;
  const unsigned ad0 = ap_delay[0], ad1 = ap_delay[1];
  const unsigned ad2 = count == 3 ? ap_delay[2] : 0u;
  int idx = 0;
  for (int b = 0; b < blocks; ++b) {
    for (int j = 0; j < 12; ++j, ++idx) {
      const unsigned rp0 = (wp0 + di0) & 1023u;
      const unsigned rp1 = (wp1 + di1) & 1023u;
      const unsigned rp2 = (wp2 + di2) & 1023u;
      float32x4_t va = vdupq_n_f32(0.0f);
      va = vsetq_lane_f32(l0[rp0], va, 0);
      va = vsetq_lane_f32(l0[1280u + rp1], va, 1);
      if constexpr (count == 3) va = vsetq_lane_f32(l0[2560u + rp2], va, 2);
      float32x4_t sample = vmlaq_f32(va, vsubq_f32(vb, va), frac_v);
      vb = va;

      const unsigned sp0 = (swp0 + ad0) & 255u;
      const unsigned sp1 = (swp1 + ad1) & 255u;
      const unsigned sp2 = (swp2 + ad2) & 255u;
      float32x4_t read = vdupq_n_f32(0.0f);
      read = vsetq_lane_f32(l0[1024u + sp0], read, 0);
      read = vsetq_lane_f32(l0[2304u + sp1], read, 1);
      if constexpr (count == 3) read = vsetq_lane_f32(l0[3584u + sp2], read, 2);
      float32x4_t write = vmlaq_f32(sample, ap_v, read);
      l0[1024u + swp0] = vgetq_lane_f32(write, 0);
      l0[2304u + swp1] = vgetq_lane_f32(write, 1);
      if constexpr (count == 3) l0[3584u + swp2] = vgetq_lane_f32(write, 2);
      float32x4_t tap = vmlsq_f32(read, write, ap_v);

      float32x4_t vin = vld1q_f32(&input[idx][0]);
      float32x4_t nv = vaddq_f32(tap, vin);
      nv = vmaxq_f32(nv, neg_high_v);
      nv = vminq_f32(nv, high_v);

      float32x4_t ny = vsubq_f32(vmlaq_f32(nv, y, ycoeff_v), x);
      x = nv;
      y = ny;

      float32x4_t t = vmlsq_f32(ny, r_v, band);
      t = vmlsq_f32(t, g_v, band);
      t = vsubq_f32(t, low);
      t = vmulq_f32(t, h_v);
      t = vmulq_f32(t, g_v);
      float32x4_t bp = vaddq_f32(band, t);
      float32x4_t q = vmulq_f32(bp, g_v);
      float32x4_t band_next = vaddq_f32(t, bp);
      float32x4_t last_next = vaddq_f32(q, low);
      low = vaddq_f32(q, last_next);
      band = band_next;
      float32x4_t z = vaddq_f32(vsubq_f32(last_next, last), last);
      last = last_next;

      l0[wp0] = vgetq_lane_f32(last, 0);
      l0[1280u + wp1] = vgetq_lane_f32(last, 1);
      if constexpr (count == 3) l0[2560u + wp2] = vgetq_lane_f32(last, 2);

      float acc = 0.0f + vgetq_lane_f32(z, 0);
      acc = acc + vgetq_lane_f32(z, 1);
      if constexpr (count == 3) acc = acc + vgetq_lane_f32(z, 2);
      else acc = acc + 0.0f;
      out[idx] = acc;

      wp0 = (wp0 - 1u) & 1023u;
      wp1 = (wp1 - 1u) & 1023u;
      wp2 = (wp2 - 1u) & 1023u;
      swp0 = (swp0 - 1u) & 255u;
      swp1 = (swp1 - 1u) & 255u;
      swp2 = (swp2 - 1u) & 255u;
    }
  }
  float32x4_t noise = vld1q_f32(noise_s);
  {
    const float32x4_t nc_v = vld1q_f32(nc_s);
    const uint32x4_t rng_mul_v = vdupq_n_u32(1664525u);
    const uint32x4_t rng_add_v = vdupq_n_u32(1013904223u);
    const uint32x4_t step_a_v = vdupq_n_u32(grid_step_a);
    const uint32x4_t step_b_v = vdupq_n_u32(grid_step_b);
    uint32_t grid_init[4] = {lane_random[0], lane_random[1], lane_random[2], 0u};
    uint32x4_t grid_state = vld1q_u32(grid_init);
    for (int b = 0; b < blocks; ++b) {
      uint32x4_t rng = grid_state;
      for (int j = 0; j < 12; ++j) {
        rng = vaddq_u32(vmulq_u32(rng, rng_mul_v), rng_add_v);
        float32x4_t raw = vsubq_f32(vmulq_n_f32(vcvtq_f32_u32(rng), 2.3283064365386963e-10f),
                                    vdupq_n_f32(0.5f));
        noise = vmlaq_f32(noise, vsubq_f32(raw, noise), nc_v);
      }
      grid_state = vaddq_u32(vmulq_u32(grid_state, step_a_v), step_b_v);
    }
  }
  float x_out[4] = {};
  float y_out[4] = {};
  float band_out[4] = {};
  float low_out[4] = {};
  float noise_out[4] = {};
  float last_out[4] = {};
  float prev_out[4] = {
      l0[(wp0 + 2u) & 1023u], l0[1280u + ((wp1 + 2u) & 1023u)],
      count == 3 ? l0[2560u + ((wp2 + 2u) & 1023u)] : 0.0f, 0.0f};
  vst1q_f32(x_out, x);
  vst1q_f32(y_out, y);
  vst1q_f32(band_out, band);
  vst1q_f32(low_out, low);
  vst1q_f32(noise_out, noise);
  vst1q_f32(last_out, last);
  unsigned wp_arr[3] = {wp0, wp1, wp2};
  unsigned swp_arr[3] = {swp0, swp1, swp2};
  for (int k = 0; k < count; ++k) {
    auto& st = voice_[k].string_;
    st.string_.write_ptr_ = wp_arr[k];
    st.stretch_.write_ptr_ = swp_arr[k];
    st.dispersion_noise_ = noise_out[k];
    st.src_phase_ = 1;
    st.dc_blocker_.last_input() = x_out[k];
    st.dc_blocker_.last_output() = y_out[k];
    st.iir_damping_filter_.band_state() = band_out[k];
    st.iir_damping_filter_.low_state() = low_out[k];
    st.out_sample_[0] = last_out[k];
    st.out_sample_[1] = prev_out[k];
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
