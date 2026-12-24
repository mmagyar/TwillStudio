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
// Main synthesis voice.

#ifndef PLAITS_DSP_VOICE_H_
#define PLAITS_DSP_VOICE_H_

#include "stmlib/stmlib.h"

#include "stmlib/dsp/filter.h"
#include "stmlib/dsp/limiter.h"
#include "stmlib/utils/buffer_allocator.h"

#include "plaits/dsp/engine/additive_engine.h"
#include "plaits/dsp/engine/bass_drum_engine.h"
#include "plaits/dsp/engine/chord_engine.h"
#include "plaits/dsp/engine/engine.h"
#include "plaits/dsp/engine/fm_engine.h"
#include "plaits/dsp/engine/grain_engine.h"
#include "plaits/dsp/engine/hi_hat_engine.h"
#include "plaits/dsp/engine/modal_engine.h"
#include "plaits/dsp/engine/noise_engine.h"
#include "plaits/dsp/engine/particle_engine.h"
#include "plaits/dsp/engine/snare_drum_engine.h"
#include "plaits/dsp/engine/speech_engine.h"
#include "plaits/dsp/engine/string_engine.h"
#include "plaits/dsp/engine/swarm_engine.h"
#include "plaits/dsp/engine/virtual_analog_engine.h"
#include "plaits/dsp/engine/waveshaping_engine.h"
#include "plaits/dsp/engine/wavetable_engine.h"

#include "plaits/dsp/engine2/chiptune_engine.h"
#include "plaits/dsp/engine2/phase_distortion_engine.h"
#include "plaits/dsp/engine2/six_op_engine.h"
#include "plaits/dsp/engine2/string_machine_engine.h"
#include "plaits/dsp/engine2/virtual_analog_vcf_engine.h"
#include "plaits/dsp/engine2/wave_terrain_engine.h"

#include "plaits/dsp/envelope.h"

#include "plaits/dsp/fx/low_pass_gate.h"

namespace plaits {

const int kMaxEngines = 24;
const int kMaxTriggerDelay = 8;
const int kTriggerDelay = int(5 * kRateRatio);
class ChannelPostProcessor {
  friend struct WaveGroup;
 public:
  ChannelPostProcessor() { }
  ~ChannelPostProcessor() { }
  
  void Init() {
    lpg_.Init();
    Reset();
  }
  
  void Reset() {
    limiter_.Init();
  }
  
#ifdef TWILL_VITA_NEON
  void LimitStrings(float gain, float* samples, size_t size) {
    Limit(gain, samples, size);
  }
#endif

  void ProcessMain(ChannelPostProcessor& other, float gain, float aux_gain, float level, float frequency,
                   float bleed, const float* in, const float* aux, short* out, size_t size) {
    lpg_.ProcessMain(other.lpg_, gain * -32767.0f * level, aux_gain * -32767.0f * level,
                     frequency, bleed, in, aux, out, size);
  }

  void ProcessPair(
      ChannelPostProcessor& other,
      float gain,
      float aux_gain,
      bool bypass_lpg,
      float low_pass_gate_gain,
      float low_pass_gate_frequency,
      float low_pass_gate_hf_bleed,
      float* in,
      float* aux_in,
      short* out,
      short* aux_out,
      size_t size,
      size_t stride) {
    if (gain < 0.0f) Limit(gain, in, size);
    if (aux_gain < 0.0f) other.Limit(aux_gain, aux_in, size);
    const float post_gain = (gain < 0.0f ? 1.0f : gain) * -32767.0f;
    const float aux_post_gain = (aux_gain < 0.0f ? 1.0f : aux_gain) * -32767.0f;
    if (!bypass_lpg) {
      lpg_.ProcessPair(other.lpg_, post_gain * low_pass_gate_gain, aux_post_gain * low_pass_gate_gain,
                       low_pass_gate_frequency, low_pass_gate_hf_bleed, in, aux_in, out, aux_out, size, stride);
    } else {
      while (size--) {
        *out = stmlib::Clip16(1 + static_cast<int32_t>(*in++ * post_gain));
        *aux_out = stmlib::Clip16(1 + static_cast<int32_t>(*aux_in++ * aux_post_gain));
        out += stride;
        aux_out += stride;
      }
    }
  }

#ifdef TWILL_VITA_NEON
  void Shape(float gain, float frequency, float bleed, float* x, int size) {
    lpg_.Shape(gain, frequency, bleed, x, size);
  }
#endif

  void Process(
      float gain,
      bool bypass_lpg,
      float low_pass_gate_gain,
      float low_pass_gate_frequency,
      float low_pass_gate_hf_bleed,
      float* in,
      short* out,
      size_t size,
      size_t stride) {
    if (gain < 0.0f) {
      Limit(gain, in, size);
    }
    const float post_gain = (gain < 0.0f ? 1.0f : gain) * -32767.0f;
    if (!bypass_lpg) {
      lpg_.Process(
          post_gain * low_pass_gate_gain,
          low_pass_gate_frequency,
          low_pass_gate_hf_bleed,
          in,
          out,
          size,
          stride);
    } else {
      while (size--) {
        *out = stmlib::Clip16(1 + static_cast<int32_t>(*in++ * post_gain));
        out += stride;
      }
    }
  }
  
 private:
  void Limit(float gain, float* samples, size_t size) {
    limiter_.Process(-gain, samples, size, ScaleCoefficient(0.05f), ScaleCoefficient(0.00002f));
  }

  stmlib::Limiter limiter_;
  LowPassGate lpg_;
  
  DISALLOW_COPY_AND_ASSIGN(ChannelPostProcessor);
};

struct Patch {
  float note;
  float harmonics;
  float timbre;
  float morph;
  float frequency_modulation_amount;
  float timbre_modulation_amount;
  float morph_modulation_amount;

  int engine;
  float decay;
  float lpg_colour;
};

struct Modulations {
  float engine;
  float note;
  float frequency;
  float harmonics;
  float timbre;
  float morph;
  float trigger;
  float level;

  bool frequency_patched;
  bool timbre_patched;
  bool morph_patched;
  bool trigger_patched;
  bool level_patched;
};

// char (*__foo)[sizeof(HiHatEngine)] = 1;


struct WaveInput {
  EngineParameters params;
  float attack, decay, tail, colour;
};

class Voice {
  friend struct WaveGroup;
 public:
  Voice() { }
  ~Voice() { }
  
  struct Frame {
    short out;
    short aux;
  };
  
  void Init(stmlib::BufferAllocator* allocator);
  void ReloadUserData() {
    reload_user_data_ = true;
  }
  // Twill Studio: the chiptune engine, to restart its arpeggio at each note.
  ChiptuneEngine& chiptune_engine() { return chiptune_engine_; }
  void SilenceStrings() { string_engine_.Silence(); }
  float loudest_gate_gain() const { return lpg_envelope_.loudest_gain(); }

  void Render(
      const Patch& patch,
      const Modulations& modulations,
      Frame* frames,
      size_t size, uint32_t* direct = nullptr, WaveInput* pending = nullptr,
      bool main_only = false);
  void ContinueMain(float trigger, Frame* frames, WaveInput* pending);
#ifdef TWILL_VITA_NEON
  int StringRejectReason() const { return string_engine_.RejectReason(held_.params); }
  bool RunStrings(float trigger, float* samples, int blocks) {
    if (previous_engine_index_ != 19 || string_engine_.post_processing_settings.out_gain >= 0) return false;
    if (!string_engine_.Run(held_.params, samples, blocks)) return false;
    Modulations mod = {};
    mod.trigger_patched = true;
    mod.trigger = trigger;
    for (int i = 0; i < blocks; ++i) {
      AdvanceTrigger(mod);
      decay_envelope_.Process(held_.decay * 2.0f);
    }
    lpg_envelope_.Init();
    out_post_processor_.LimitStrings(string_engine_.post_processing_settings.out_gain, samples, blocks * kBlockSize);
    const float* last = samples + (blocks - 1) * kBlockSize;
    for (int i = 0; i < kBlockSize; ++i) out_buffer_[i] = last[i];
    return true;
  }
  bool TriggerSettled(float trigger) const {
    return !lpg_envelope_.rising() && trigger_state_ == (trigger > 0.3f) &&
           std::all_of(trigger_delay_line_, trigger_delay_line_ + kMaxTriggerDelay,
                       [&](float x) { return x == trigger; });
  }
  bool RunGated(float trigger, float* samples, int blocks) {
    if (!TriggerSettled(trigger)) return false;
    const int size = blocks * static_cast<int>(kBlockSize);
    const bool ran = previous_engine_index_ == 6 ? string_machine_engine_.Run(held_.params, samples, size)
        : previous_engine_index_ == 8 && virtual_analog_engine_.Run(held_.params, samples, size);
    if (!ran) return false;
    const float gain = engines_.get(previous_engine_index_)->post_processing_settings.out_gain * -32767.0f;
    for (int i = 0; i < blocks; ++i) {
      decay_envelope_.Process(held_.decay * 2.0f);
      lpg_envelope_.ProcessPing(held_.attack, held_.decay, held_.tail, held_.colour);
      out_post_processor_.Shape(gain * lpg_envelope_.gain(), lpg_envelope_.frequency(), lpg_envelope_.hf_bleed(),
                                samples + i * kBlockSize, static_cast<int>(kBlockSize));
    }
    const float32x4_t scale = vdupq_n_f32(1.0f / 32768.0f), one = vdupq_n_f32(1.0f);
    for (int i = 0; i < size; i += 4) {
      const float32x4_t x = vmulq_f32(vld1q_f32(samples + i), scale);
      vst1q_f32(samples + i, vmaxq_f32(vminq_f32(x, one), vnegq_f32(one)));
    }
    return true;
  }
#endif
  inline int active_engine() const { return previous_engine_index_; }
    
 private:
#ifdef TWILL_VITA_NEON
  static constexpr uint32_t kMainOnlyEngines =
      1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 11 |
      1u << 12 | 1u << 13 | 1u << 14 | 1u << 16 | 1u << 17 | 1u << 19 | 1u << 20 | 1u << 21 | 1u << 22 | 1u << 23;
#else
  static constexpr uint32_t kMainOnlyEngines = 1u << 19;
#endif
  float* AuxBuffer(int engine, bool main_only) {
    return main_only && (kMainOnlyEngines >> engine & 1) ? nullptr : aux_buffer_;
  }
  WaveInput held_;
  bool AdvanceTrigger(const Modulations& modulations);
  
  inline float ApplyModulations(
      float base_value,
      float modulation_amount,
      bool use_external_modulation,
      float external_modulation,
      bool use_internal_envelope,
      float envelope,
      float default_internal_modulation,
      float minimum_value,
      float maximum_value) {
    float value = base_value;
    modulation_amount *= std::max(fabsf(modulation_amount) - 0.05f, 0.05f);
    modulation_amount *= 1.05f;
    
    float modulation = use_external_modulation
        ? external_modulation
        : (use_internal_envelope ? envelope : default_internal_modulation);
    value += modulation_amount * modulation;
    CONSTRAIN(value, minimum_value, maximum_value);
    return value;
  }

  VirtualAnalogEngine virtual_analog_engine_;
  WaveshapingEngine waveshaping_engine_;
  FMEngine fm_engine_;
  GrainEngine grain_engine_;
  AdditiveEngine additive_engine_;
  WavetableEngine wavetable_engine_;
  ChordEngine chord_engine_;
  SpeechEngine speech_engine_;

  SwarmEngine swarm_engine_;
  NoiseEngine noise_engine_;
  ParticleEngine particle_engine_;
  StringEngine string_engine_;
  ModalEngine modal_engine_;
  BassDrumEngine bass_drum_engine_;
  SnareDrumEngine snare_drum_engine_;
  HiHatEngine hi_hat_engine_;
  
  VirtualAnalogVCFEngine virtual_analog_vcf_engine_;
  PhaseDistortionEngine phase_distortion_engine_;
  SixOpEngine six_op_engine_;
  WaveTerrainEngine wave_terrain_engine_;
  StringMachineEngine string_machine_engine_;
  ChiptuneEngine chiptune_engine_;

  stmlib::HysteresisQuantizer2 engine_quantizer_;
  
  bool reload_user_data_;
  int previous_engine_index_;
  float engine_cv_;
  
  float previous_note_;
  bool trigger_state_;
  float short_decay_input_ = -1, short_decay_ = 0;
  float decay_tail_decay_input_ = -1, decay_tail_hf_input_ = -1, decay_tail_ = 0;
  float compressed_level_input_ = -1, compressed_level_ = 0;
  
  DecayEnvelope decay_envelope_;
  LPGEnvelope lpg_envelope_;
  
  float trigger_delay_line_[kMaxTriggerDelay];
  DelayLine<float, kMaxTriggerDelay> trigger_delay_;
  
  ChannelPostProcessor out_post_processor_;
  ChannelPostProcessor aux_post_processor_;
  
  EngineRegistry<kMaxEngines> engines_;
  
  float out_buffer_[kMaxBlockSize];
  float aux_buffer_[kMaxBlockSize];
  
  DISALLOW_COPY_AND_ASSIGN(Voice);
};

}  // namespace plaits

#endif  // PLAITS_DSP_VOICE_H_
