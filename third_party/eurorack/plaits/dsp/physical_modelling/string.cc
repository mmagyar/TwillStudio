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
// Comb filter / KS string. "Lite" version of the implementation used in Rings.

#include "plaits/dsp/physical_modelling/string.h"

#include <cmath>

#include "stmlib/dsp/dsp.h"
#include "stmlib/dsp/parameter_interpolator.h"
#include "stmlib/dsp/units.h"
#include "stmlib/utils/random.h"

#include "plaits/dsp/dsp.h"
#include "plaits/resources.h"

namespace plaits {
  
using namespace std;
using namespace stmlib;

void String::Init(BufferAllocator* allocator) {
#ifdef TWILL_VITA_NEON
  string_.Init(allocator->Allocate<float>(kDelayLineSize + kDelayLinePadding));
  stretch_.Init(allocator->Allocate<float>(kDelayLineSize / 4 + kDelayLinePadding));
#else
  string_.Init(allocator->Allocate<float>(kDelayLineSize));
  stretch_.Init(allocator->Allocate<float>(kDelayLineSize / 4));
#endif
  delay_ = 100.0f;
  Reset();
}

void String::Reset() {
  string_.Reset();
  stretch_.Reset();
  iir_damping_filter_.Init();
  dc_blocker_.Init(1.0f - 20.0f / kSampleRate);
  dispersion_noise_ = 0.0f;
  curved_bridge_ = 0.0f;
  out_sample_[0] = out_sample_[1] = 0.0f;
  src_phase_ = 0.0f;
  prepared_ = false;
}

void String::Process(
    float f0,
    float non_linearity_amount,
    float brightness,
    float damping,
    const float* in,
    float* out,
    size_t size, bool unexcited, uint32_t* random) {
  if (unexcited && f0 == 0.0f) {
    for (size_t i = 0; i < size; ++i) out[i] += 0.0f;
    return;
  }
  float amount = fabsf(non_linearity_amount);
  if (!prepared_ || last_f0_ != f0 || last_amount_ != amount ||
      last_brightness_ != brightness || last_damping_ != damping) {
    Prepare(f0, amount, brightness, damping);
  }
  if (non_linearity_amount <= 0.0f) {
    ProcessInternal<STRING_NON_LINEARITY_CURVED_BRIDGE>(
        in, out, size, unexcited, random);
  } else {
    ProcessInternal<STRING_NON_LINEARITY_DISPERSION>(
        in, out, size, unexcited, random);
  }
}

void String::Prepare(float f0, float non_linearity_amount, float brightness, float damping) {
  prepared_ = true;
  last_f0_ = f0;
  last_amount_ = non_linearity_amount;
  last_brightness_ = brightness;
  last_damping_ = damping;
  float delay = 1.0f / f0;
  CONSTRAIN(delay, 4.0f, kDelayLineSize - 4.0f);

  src_ratio_ = delay * f0;
  if (src_ratio_ >= 0.9999f) src_ratio_ = 1.0f;

  float damping_cutoff = min(
      12.0f + damping * damping * 60.0f + brightness * 24.0f,
      84.0f);
  float damping_f = min(f0 * SemitonesToRatio(damping_cutoff), 0.499f);

  // Crossfade to infinite decay.
  if (damping >= 0.95f) {
    float to_infinite = 20.0f * (damping - 0.95f);
    brightness += to_infinite * (1.0f - brightness);
    damping_f += to_infinite * (0.4999f - damping_f);
    damping_cutoff += to_infinite * (128.0f - damping_cutoff);
  }

  iir_damping_filter_.set_f_q<FREQUENCY_FAST>(damping_f, 0.5f);

  float damping_compensation = Interpolate(lut_svf_shift, damping_cutoff, 1.0f);

  target_delay_ = delay * damping_compensation;
  if (PLAITS_SAMPLE_RATE != 48000) {
    float reference_f = min(
        f0 * kRateRatio * SemitonesToRatio(min(damping_cutoff, 84.0f)), 0.499f);
    if (damping >= 0.95f) {
      reference_f += 20.0f * (damping - 0.95f) * (0.4999f - reference_f);
    }
    target_delay_ += kRateRatio / OnePole::tan<FREQUENCY_FAST>(reference_f) -
        1.0f / iir_damping_filter_.g();
  }

  stretch_point_ = non_linearity_amount * (2.0f - non_linearity_amount) * 0.225f;
  stretch_correction_ = (160.0f / kSampleRate) * delay;
  CONSTRAIN(stretch_correction_, 1.0f, 2.1f);

  float noise_amount_sqrt = non_linearity_amount > 0.75f
      ? 4.0f * (non_linearity_amount - 0.75f)
      : 0.0f;
  noise_amount_ = noise_amount_sqrt * noise_amount_sqrt * 0.1f;
  noise_filter_ = 0.06f + 0.94f * brightness * brightness;
  if (PLAITS_SAMPLE_RATE != 48000) {
    const float variance = noise_filter_ / (2.0f - noise_filter_);
    noise_filter_ = ScaleCoefficient(noise_filter_);
    noise_amount_ *= sqrtf(variance * (2.0f - noise_filter_) / noise_filter_);
  }

  float bridge_curving_sqrt = non_linearity_amount;
  bridge_curving_ = bridge_curving_sqrt * bridge_curving_sqrt * 0.01f;

  ap_gain_ = -0.618f * non_linearity_amount / (0.15f + fabsf(non_linearity_amount));
}

template<StringNonLinearity non_linearity>
void String::ProcessInternal(
    const float* in,
    float* out,
    size_t size, bool unexcited, uint32_t* random) {
  ParameterInterpolator delay_modulation(&delay_, target_delay_, size);
  auto store = [&](float s) {
    s += *in;
    CONSTRAIN(s, -20.0f, +20.0f);

    dc_blocker_.Process(&s, 1);
    s = iir_damping_filter_.Process<FILTER_MODE_LOW_PASS>(s);
    string_.Write(s);

    out_sample_[1] = out_sample_[0];
    out_sample_[0] = s;
  };
  auto advance = [&]() {
    float delay = delay_modulation.Next();
    float s = 0.0f;

    if (non_linearity == STRING_NON_LINEARITY_DISPERSION) {
      float noise = (random ? Random::GetFloat(*random) : Random::GetFloat()) - 0.5f;
      ONE_POLE(dispersion_noise_, noise, noise_filter_)
      delay *= 1.0f + dispersion_noise_ * noise_amount_;
    } else {
      delay *= 1.0f - curved_bridge_ * bridge_curving_;
    }

    if (non_linearity == STRING_NON_LINEARITY_DISPERSION) {
      float ap_delay = delay * stretch_point_;
      float main_delay = delay - ap_delay * (0.408f - stretch_point_ * 0.308f) * stretch_correction_;
      if (ap_delay >= kMinStretchDelay && main_delay >= kMinStretchDelay) {
        s = string_.Read(main_delay);
        s = stretch_.Allpass(s, ap_delay, ap_gain_);
      } else {
        s = string_.ReadHermite(delay);
      }
    } else {
      s = string_.ReadHermite(delay);
    }

    if (non_linearity == STRING_NON_LINEARITY_CURVED_BRIDGE) {
      float value = fabsf(s) - 0.025f;
      float sign = s > 0.0f ? 1.0f : -1.5f;
      curved_bridge_ = (fabsf(value) + value) * sign;
    }

    store(s);
  };
  if (src_ratio_ == 1.0f) {
    src_phase_ = 1.0f;
    if (non_linearity == STRING_NON_LINEARITY_DISPERSION &&
        noise_amount_ == 0.0f && delay_modulation.subsample(1.0f) == delay_) {
      uint32_t random_state = random ? *random : Random::state();
      float noise_state = dispersion_noise_;
      size_t i = 0;
#ifdef TWILL_VITA_NEON
      for (; i + 4 <= size; i += 4) {
        auto noise = vsubq_f32(Random::Four(random_state), vdupq_n_f32(0.5f));
        for (int k = 0; k < 4; ++k) {
          ONE_POLE(noise_state, noise[k], noise_filter_)
        }
      }
#endif
      for (; i < size; ++i) {
        float noise = Random::GetFloat(random_state) - 0.5f;
        ONE_POLE(noise_state, noise, noise_filter_)
      }
      if (random) *random = random_state;
      else Random::Seed(random_state);
      dispersion_noise_ = noise_state;
      const float delay = delay_;
      const float ap_delay = delay * stretch_point_;
      const float main_delay = delay - ap_delay * (0.408f - stretch_point_ * 0.308f) * stretch_correction_;
      if (unexcited) {
        string_.AdvanceZeros(size);
        if (ap_delay >= kMinStretchDelay && main_delay >= kMinStretchDelay) stretch_.AdvanceZeros(size);
        for (size_t i = 0; i < size; ++i) out[i] += 0.0f;
        return;
      }
      auto output = [&](float s) {
        store(s);
        *out++ += Crossfade(out_sample_[1], out_sample_[0], 1.0f);
        ++in;
      };
      if (ap_delay >= kMinStretchDelay && main_delay >= kMinStretchDelay) {
        while (size--) output(stretch_.Allpass(string_.Read(main_delay), ap_delay, ap_gain_));
      } else {
        while (size--) output(string_.ReadHermite(delay));
      }
      return;
    }
    while (size--) {
      advance();
      *out++ += Crossfade(out_sample_[1], out_sample_[0], 1.0f);
      ++in;
    }
  } else {
    while (size--) {
      src_phase_ += src_ratio_;
      if (src_phase_ > 1.0f) {
        src_phase_ -= 1.0f;
        advance();
      }
      *out++ += Crossfade(out_sample_[1], out_sample_[0], src_phase_);
      ++in;
    }
  }
}

}  // namespace plaits
