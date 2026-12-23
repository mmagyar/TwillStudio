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
// 8x8x3 wave terrain.

#include "plaits/dsp/engine/wavetable_engine.h"

#include <algorithm>

#include "plaits/resources.h"

namespace plaits {

using namespace std;
using namespace stmlib;

const int kNumBanks = 4;
const int kNumWavesPerBank = 64;
const int kNumWaves = 192;
const int kNumCustomWaves = 15;

const size_t kTableSize = 128;
const float kTableSizeF = float(kTableSize);

void WavetableEngine::Init(BufferAllocator* allocator) {
  phase_ = 0.0f;

  x_lp_ = 0.0f;
  y_lp_ = 0.0f;
  z_lp_ = 0.0f;
  
  x_pre_lp_ = 0.0f;
  y_pre_lp_ = 0.0f;
  z_pre_lp_ = 0.0f;

  previous_x_ = 0.0f;
  previous_y_ = 0.0f;
  previous_z_ = 0.0f;
  previous_f0_ = a0;

  diff_out_.Init();
  
  wave_map_ = allocator->Allocate<const int16_t*>(kNumBanks * kNumWavesPerBank);
}

void WavetableEngine::Reset() {
  
}

void WavetableEngine::LoadUserData(const uint8_t* user_data) {
#ifdef TWILL_VITA_NEON
  factory_ = user_data == nullptr;
#endif
  for (int bank = 0; bank < kNumBanks; ++bank) {
    for (int wave = 0; wave < kNumWavesPerBank; ++wave) {
      int i = bank * kNumWavesPerBank + wave;

      int w = i;
      if (bank == kNumBanks - 1) {
        w = user_data ? user_data[wave] : (w * 101 % kNumWaves);
      }

      const int16_t* base = wav_integrated_waves;
      if (w >= kNumWaves) {
        base = (const int16_t*)(user_data + 64);
        w = min(w - kNumWaves, kNumCustomWaves);
      }
      wave_map_[i] = base + size_t(w) * (kTableSize + 4);
    }
  }
}

inline float Clamp(float x, float amount) {
  x = x - 0.5f;
  x *= amount;
  CONSTRAIN(x, -0.5f, 0.5f);
  x += 0.5f;
  return x;
}

inline float WavetableEngine::ReadWave(
    int x,
    int y,
    int z,
    int phase_integral,
    float phase_fractional) {
  return InterpolateWaveHermite(
      wave_map_[x + y * 8 + z * kNumWavesPerBank],
      phase_integral,
      phase_fractional);
}

WavetableEngine::Targets WavetableEngine::Prepare(const EngineParameters& parameters) {
  const float f0 = NoteToFrequency(parameters.note);
  
  ONE_POLE(x_pre_lp_, parameters.timbre * 6.9999f, ScaleCoefficient(0.2f));
  ONE_POLE(y_pre_lp_, parameters.morph * 6.9999f, ScaleCoefficient(0.2f));
  ONE_POLE(z_pre_lp_, parameters.harmonics * 6.9999f, ScaleCoefficient(0.05f));
  
  const float x = x_pre_lp_;
  const float y = y_pre_lp_;
  const float z = z_pre_lp_;
  
  const float quantization = min(max(z - 3.0f, 0.0f), 1.0f);
  const float lp_coefficient = min(
      max(2.0f * f0 * (4.0f - 3.0f * quantization), 0.01f * kPeriodRatio), 0.1f * kPeriodRatio);
  
  MAKE_INTEGRAL_FRACTIONAL(x);
  MAKE_INTEGRAL_FRACTIONAL(y);
  MAKE_INTEGRAL_FRACTIONAL(z);
  
  x_fractional += quantization * (Clamp(x_fractional, 16.0f) - x_fractional);
  y_fractional += quantization * (Clamp(y_fractional, 16.0f) - y_fractional);
  z_fractional += quantization * (Clamp(z_fractional, 16.0f) - z_fractional);
  
  return {f0, float(x_integral) + x_fractional, float(y_integral) + y_fractional,
          float(z_integral) + z_fractional, lp_coefficient};
}

void WavetableEngine::Render(const EngineParameters& parameters, float* out, float* aux,
                              size_t size, bool* already_enveloped) {
  const auto target = Prepare(parameters);
  const float lp_coefficient = target.lp;
  ParameterInterpolator x_modulation(&previous_x_, target.x, size);
  ParameterInterpolator y_modulation(&previous_y_, target.y, size);
  ParameterInterpolator z_modulation(&previous_z_, target.z, size);
  ParameterInterpolator f0_modulation(&previous_f0_, target.f, size);
  
  while (size--) {
    const float f0 = f0_modulation.Next();
    
    const float gain = (1.0f / (f0 * 131072.0f)) * (0.95f - f0 * kRateRatio);
    const float cutoff = min(kTableSizeF * f0, 1.0f);
    
    ONE_POLE(x_lp_, x_modulation.Next(), lp_coefficient);
    ONE_POLE(y_lp_, y_modulation.Next(), lp_coefficient);
    ONE_POLE(z_lp_, z_modulation.Next(), lp_coefficient);
    
    const float x = x_lp_;
    const float y = y_lp_;
    const float z = z_lp_;

    MAKE_INTEGRAL_FRACTIONAL(x);
    MAKE_INTEGRAL_FRACTIONAL(y);
    MAKE_INTEGRAL_FRACTIONAL(z);

    phase_ += f0;
    if (phase_ >= 1.0f) {
      phase_ -= 1.0f;
    }
    
    const float p = phase_ * kTableSizeF;
    MAKE_INTEGRAL_FRACTIONAL(p);
    
    {
      int x0 = x_integral;
      int x1 = min(x_integral + 1, 7);
      int y0 = y_integral;
      int y1 = min(y_integral + 1, 7);
      int z0 = z_integral;
      int z1 = min(z_integral + 1, 7);
      
      if (z0 >= 4) {
        z0 = 7 - z0;
      }
      if (z1 >= 4) {
        z1 = 7 - z1;
      }
      
      const auto read_plane = [&](int bank) {
        float a = ReadWave(x0, y0, bank, p_integral, p_fractional);
        float b = ReadWave(x1, y0, bank, p_integral, p_fractional);
        float c = ReadWave(x0, y1, bank, p_integral, p_fractional);
        float d = ReadWave(x1, y1, bank, p_integral, p_fractional);
        float row0 = a + (b - a) * x_fractional;
        float row1 = c + (d - c) * x_fractional;
        return row0 + (row1 - row0) * y_fractional;
      };
      float xyz0 = read_plane(z0);
      float xyz1 = z0 == z1 ? xyz0 : read_plane(z1);

      float mix = xyz0 + (xyz1 - xyz0) * z_fractional;
      mix = diff_out_.Process(cutoff, mix) * gain;
      *out++ = mix;
      if (aux) *aux++ = static_cast<float>(static_cast<int>(mix * 32.0f)) / 32.0f;
    }
  }
}

}  // namespace plaits
