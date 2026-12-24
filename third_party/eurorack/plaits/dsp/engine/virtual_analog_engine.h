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
// 2 variable shape oscillators with sync and crossfading.

#ifndef PLAITS_DSP_ENGINE_VIRTUAL_ANALOG_ENGINE_H_
#define PLAITS_DSP_ENGINE_VIRTUAL_ANALOG_ENGINE_H_

#include "plaits/dsp/engine/engine.h"
#include "plaits/dsp/oscillator/variable_saw_oscillator.h"
#include "plaits/dsp/oscillator/variable_shape_oscillator.h"

#define VA_VARIANT 2

namespace plaits {
  
class VirtualAnalogEngine : public Engine {
 public:
  VirtualAnalogEngine() { }
  ~VirtualAnalogEngine() { }
  
  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);
#ifdef TWILL_VITA_NEON
  bool Run(const EngineParameters& parameters, float* out, int size);
#endif
  
 private:
  float ComputeDetuning(float detune) const;
  
  VariableShapeOscillator primary_;
  VariableShapeOscillator auxiliary_;

  VariableShapeOscillator sync_;
  VariableSawOscillator variable_saw_;

  float auxiliary_amount_;
  float xmod_amount_;
  float* temp_buffer_;
  struct Cached {
    float note = 0, harmonics = 0, timbre = 0, morph = 0;
    float sync_amount = 0, auxiliary_detune = 0;
    float primary_f = 0, auxiliary_f = 0, primary_sync_f = 0, auxiliary_sync_f = 0;
    float shape = 0, pw = 0, square_pw = 0, square_sync_ratio = 0, square_gain = 0;
    float saw_pw = 0, saw_shape = 0, saw_gain = 0, square_sync_f = 0;
    float square_gain_scaled = 0, saw_gain_scaled = 0;
    bool valid = false, steady = false;
  };
  Cached cache_;
  
  DISALLOW_COPY_AND_ASSIGN(VirtualAnalogEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE_VIRTUAL_ANALOG_ENGINE_H_