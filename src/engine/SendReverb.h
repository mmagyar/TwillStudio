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
// The send reverb: Clouds' reverb (third_party/eurorack/clouds/dsp/fx/reverb.h), unchanged but for
// the format of its delay memory, a template parameter here. FORMAT_32_BIT keeps the tail in floats, so
// it fades smoothly; FORMAT_12_BIT is the original (12 bits in each 16-bit word), whose tail turns
// grainy as it fades and stops at about -60 dB: the Lo-fi reverb. Its memory is 16384 of
// DataType<F>::T, zeroed by Init. Rate scales its delay lengths, modulation and damping.

#pragma once
#include <cmath>

// clouds' headers use FloatFrame without including frame.h.
#include "clouds/dsp/frame.h"
#include "clouds/dsp/fx/fx_engine.h"

namespace twill {

template <clouds::Format F, int Rate = 48000>
class ReverbT {
  static constexpr int scaled(int frames) { return (frames * (Rate / 1000) + 24) / 48; }
  static constexpr float kRatio = float(Rate) / 48000.0f;

 public:
  ReverbT() { }
  ~ReverbT() { }
  
  void Init(typename clouds::DataType<F>::T* buffer) {
    engine_.Init(buffer);
    engine_.SetLFOFrequency(clouds::LFO_1, 0.5f / (32000.0f * kRatio));
    engine_.SetLFOFrequency(clouds::LFO_2, 0.3f / (32000.0f * kRatio));
    lp_ = 0.7f;
    diffusion_ = 0.625f;
  }
  
  void Process(clouds::FloatFrame* in_out, size_t size) {
    // This is the Griesinger topology described in the Dattorro paper
    // (4 AP diffusers on the input, then a loop of 2x 2AP+1Delay).
    // Modulation is applied in the loop of the first diffuser AP for additional
    // smearing; and to the two long delays for a slow shimmer/chorus effect.
    typedef typename E::template Reserve<scaled(113),
      typename E::template Reserve<scaled(162),
      typename E::template Reserve<scaled(241),
      typename E::template Reserve<scaled(399),
      typename E::template Reserve<scaled(1653),
      typename E::template Reserve<scaled(2038),
      typename E::template Reserve<scaled(3411),
      typename E::template Reserve<scaled(1913),
      typename E::template Reserve<scaled(1663),
      typename E::template Reserve<scaled(4782)> > > > > > > > > > Memory;
    typename E::template DelayLine<Memory, 0> ap1;
    typename E::template DelayLine<Memory, 1> ap2;
    typename E::template DelayLine<Memory, 2> ap3;
    typename E::template DelayLine<Memory, 3> ap4;
    typename E::template DelayLine<Memory, 4> dap1a;
    typename E::template DelayLine<Memory, 5> dap1b;
    typename E::template DelayLine<Memory, 6> del1;
    typename E::template DelayLine<Memory, 7> dap2a;
    typename E::template DelayLine<Memory, 8> dap2b;
    typename E::template DelayLine<Memory, 9> del2;
    typename E::Context c;

    const float kap = diffusion_;
    const float klp = lp_;
    const float krt = reverb_time_;
    const float amount = amount_;
    const float gain = input_gain_;

    float lp_1 = lp_decay_1_;
    float lp_2 = lp_decay_2_;

#ifdef TWILL_VITA_NEON
    const auto low_pass = [klp](float32x4_t x, float& state) {
      const float keep = 1.0f - klp;
      const float keep2 = keep * keep;
      const float32x4_t zero = vdupq_n_f32(0.0f);
      const float32x4_t fade = {keep2 * keep2, keep2 * keep, keep2, keep};
      x = vmlaq_n_f32(x, vextq_f32(x, zero, 1), keep);
      x = vmlaq_n_f32(x, vextq_f32(x, zero, 2), keep2);
      x = vmlaq_n_f32(vmulq_n_f32(x, klp), fade, state);
      state = vgetq_lane_f32(x, 0);
      return x;
    };
    const auto reversed = [](float32x4_t x) {
      x = vrev64q_f32(x);
      return vcombine_f32(vget_high_f32(x), vget_low_f32(x));
    };
    const auto run_four = [&] {
      typename E::Four four;
      if (!engine_.StartFour(&four)) return false;
      const float32x4_t smear = four.Interpolate(ap1, 10.0f * kRatio, clouds::LFO_1, 60.0f * kRatio);
      const float32x4_t loop = four.Interpolate(del2, 4680.0f * kRatio, clouds::LFO_2, 100.0f * kRatio);
      four.Store(ap1, scaled(100), smear);

      float32x4x2_t io = vld2q_f32(&in_out->l);
      float32x4_t x = vmulq_n_f32(reversed(vaddq_f32(io.val[0], io.val[1])), gain);
      x = four.AllPass(ap1, x, kap);
      x = four.AllPass(ap2, x, kap);
      x = four.AllPass(ap3, x, kap);
      const float32x4_t diffused = four.AllPass(ap4, x, kap);

      x = low_pass(vmlaq_n_f32(diffused, loop, krt), lp_1);
      x = four.AllPass(dap1a, x, -kap);
      x = four.AllPass(dap1b, x, kap);
      four.Store(del1, 0, x);
      io.val[0] = vmlaq_n_f32(io.val[0], vsubq_f32(reversed(vaddq_f32(x, x)), io.val[0]), amount);

      x = low_pass(vmlaq_n_f32(diffused, four.Tail(del1), krt), lp_2);
      x = four.AllPass(dap2a, x, kap);
      x = four.AllPass(dap2b, x, -kap);
      four.Store(del2, 0, x);
      io.val[1] = vmlaq_n_f32(io.val[1], vsubq_f32(reversed(vaddq_f32(x, x)), io.val[1]), amount);
      vst2q_f32(&in_out->l, io);
      in_out += 4;
      return true;
    };
#endif

    while (size) {
#ifdef TWILL_VITA_NEON
      if (size >= 4 && run_four()) {
        size -= 4;
        continue;
      }
#endif
      --size;
      float wet;
      float apout = 0.0f;
      engine_.Start(&c);
      
      // Smear AP1 inside the loop.
      c.Interpolate(ap1, 10.0f * kRatio, clouds::LFO_1, 60.0f * kRatio, 1.0f);
      c.Write(ap1, scaled(100), 0.0f);
      
      c.Read(in_out->l + in_out->r, gain);

      // Diffuse through 4 allpasses.
      c.Read(ap1 TAIL, kap);
      c.WriteAllPass(ap1, -kap);
      c.Read(ap2 TAIL, kap);
      c.WriteAllPass(ap2, -kap);
      c.Read(ap3 TAIL, kap);
      c.WriteAllPass(ap3, -kap);
      c.Read(ap4 TAIL, kap);
      c.WriteAllPass(ap4, -kap);
      c.Write(apout);
      
      // Main reverb loop.
      c.Load(apout);
      c.Interpolate(del2, 4680.0f * kRatio, clouds::LFO_2, 100.0f * kRatio, krt);
      c.Lp(lp_1, klp);
      c.Read(dap1a TAIL, -kap);
      c.WriteAllPass(dap1a, kap);
      c.Read(dap1b TAIL, kap);
      c.WriteAllPass(dap1b, -kap);
      c.Write(del1, 2.0f);
      c.Write(wet, 0.0f);

      in_out->l += (wet - in_out->l) * amount;

      c.Load(apout);
      // c.Interpolate(del1, 4450.0f, LFO_1, 50.0f, krt);
      c.Read(del1 TAIL, krt);
      c.Lp(lp_2, klp);
      c.Read(dap2a TAIL, kap);
      c.WriteAllPass(dap2a, -kap);
      c.Read(dap2b TAIL, -kap);
      c.WriteAllPass(dap2b, kap);
      c.Write(del2, 2.0f);
      c.Write(wet, 0.0f);

      in_out->r += (wet - in_out->r) * amount;
      
      ++in_out;
    }
    
    lp_decay_1_ = lp_1;
    lp_decay_2_ = lp_2;
  }
  
  inline void set_amount(float amount) {
    amount_ = amount;
  }
  
  inline void set_input_gain(float input_gain) {
    input_gain_ = input_gain;
  }

  inline void set_time(float reverb_time) {
    reverb_time_ = reverb_time;
  }
  
  inline void set_diffusion(float diffusion) {
    diffusion_ = diffusion;
  }
  
  inline void set_lp(float lp) {
    lp_ = Rate == 48000 ? lp : 1.0f - powf(1.0f - lp, 1.0f / kRatio);
  }
  
 private:
  typedef clouds::FxEngine<16384, F> E;
  E engine_;
  
  float amount_;
  float input_gain_;
  float reverb_time_;
  float diffusion_;
  float lp_;
  
  float lp_decay_1_;
  float lp_decay_2_;
};

}  // namespace twill
