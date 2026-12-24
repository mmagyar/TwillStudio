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

#ifndef PLAITS_DSP_ENGINE_STRING_ENGINE_H_
#define PLAITS_DSP_ENGINE_STRING_ENGINE_H_

#include "plaits/dsp/engine/engine.h"
#include "plaits/dsp/physical_modelling/string_voice.h"

namespace plaits {

const int kNumStrings = 3;

class StringEngine : public Engine {
 public:
  StringEngine() { }
  ~StringEngine() { }
  
  virtual void Init(stmlib::BufferAllocator* allocator);
  virtual void Reset();
  void Silence();
  virtual void LoadUserData(const uint8_t* user_data) { }
  virtual void Render(const EngineParameters& parameters,
      float* out,
      float* aux,
      size_t size,
      bool* already_enveloped);

#ifdef TWILL_VITA_NEON
  static constexpr int kRunBlocks = 8;
  bool Run(const EngineParameters& p, float* out, int blocks);
  int RejectReason(const EngineParameters& p) const;
#endif

 private:
#ifdef TWILL_VITA_NEON
  bool Silent(int string) const { return f0_[string] == 0.0f && voice_[string].unexcited_; }
  template <int count>
  static void RunSteady(struct SteadyString* strings, const float (*input)[kRunBlocks * 12], float* out, int size,
                        bool add);
  bool Steady(const EngineParameters& p, float* out, int blocks);
#endif
  StringVoice voice_[kNumStrings];

  float f0_[kNumStrings];
  bool stale_[kNumStrings];
  float last_note_;
  DelayLine<float, 16> f0_delay_;
  int active_string_;
  float* temp_buffer_;
  
  DISALLOW_COPY_AND_ASSIGN(StringEngine);
};

}  // namespace plaits

#endif  // PLAITS_DSP_ENGINE_STRING_ENGINE_H_