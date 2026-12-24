// Copyright 2021 Emilie Gillet.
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
// String machine emulation with filter and chorus.

#include "plaits/dsp/engine2/string_machine_engine.h"

#include <algorithm>

#include "plaits/resources.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void StringMachineEngine::Init(BufferAllocator* allocator) {
  for (int i = 0; i < kChordNumNotes; ++i) {
#ifdef TWILL_VITA_NEON
    StringSynthOscillator voice;
    voice.Init();
    voice.Store(oscillators_, i);
#else
    divide_down_voice_[i].Init();
#endif
  }
  chords_.Init(allocator);
  morph_lp_ = 0.0f;
  timbre_lp_ = 0.0f;
  svf_[0].Init();
  svf_[1].Init();
  ensemble_.Init(allocator->Allocate<Ensemble::E::T>(Ensemble::kBufferSize));
}

void StringMachineEngine::Reset() {
#ifdef TWILL_VITA_NEON
  oscillators_.size = 0;
  cache_valid_ = false;
#endif
  chords_.Reset();
  ensemble_.Reset();
}

const int kRegistrationTableSize = 11;
const float registrations[kRegistrationTableSize][kChordNumHarmonics * 2] = {
  { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f },    // Saw
  { 0.5f, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f },    // Saw + saw
  { 0.4f, 0.0f, 0.2f, 0.0f, 0.4f, 0.0f },    // Full saw
  { 0.3f, 0.0f, 0.0f, 0.3f, 0.0f, 0.4f },    // Full saw + square hybrid
  { 0.3f, 0.0f, 0.0f, 0.0f, 0.0f, 0.7f },    // Saw + high square harmo
  { 0.2f, 0.0f, 0.0f, 0.2f, 0.0f, 0.6f },    // Weird hybrid
  { 0.0f, 0.2f, 0.1f, 0.0f, 0.2f, 0.5f },    // Sawsquare high harmo
  { 0.0f, 0.3f, 0.0f, 0.3f, 0.0f, 0.4f },    // Square high armo
  { 0.0f, 0.4f, 0.0f, 0.3f, 0.0f, 0.3f },    // Full square
  { 0.0f, 0.5f, 0.0f, 0.5f, 0.0f, 0.0f },    // Square + Square
  { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f },    // Square
};

void StringMachineEngine::ComputeRegistration(
    float registration,
    float* amplitudes) {
  registration *= (kRegistrationTableSize - 1.001f);
  MAKE_INTEGRAL_FRACTIONAL(registration);
  
  for (int i = 0; i < kChordNumHarmonics * 2; ++i) {
    float a = registrations[registration_integral][i];
    float b = registrations[registration_integral + 1][i];
    amplitudes[i] = a + (b - a) * registration_fractional;
  }
}

void StringMachineEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  morph_lp_ += ScaleCoefficient(0.1f) * (parameters.morph - morph_lp_);
  timbre_lp_ += ScaleCoefficient(0.1f) * (parameters.timbre - timbre_lp_);

  float f0, cutoff;
#ifdef TWILL_VITA_NEON
  static_assert(kChordNumNotes == 4);
  const bool use_cache = cache_valid_ && parameters.note == cached_note_ &&
                         parameters.harmonics == cached_harmonics_param_ &&
                         parameters.timbre == cached_timbre_param_ && morph_lp_ == cached_morph_lp_;
  if (use_cache) {
    f0 = cached_f0_;
    cutoff = cached_cutoff_;
  } else {
    chords_.set_chord(parameters.harmonics);
    float registration = max(morph_lp_, 0.0f);
    ComputeRegistration(registration, cached_registration_);
    cached_registration_[kChordNumHarmonics * 2] = 0.0f;
    f0 = NoteToFrequency(parameters.note) * 0.998f;
    for (int i = 0; i < 4; ++i) cached_tones_[i] = f0 * chords_.ratio(i);
    cutoff = 2.2f * f0 * SemitonesToRatio(120.0f * parameters.timbre);
    svf_[0].set_f_q<FREQUENCY_DIRTY>(cutoff, 1.0f);
    svf_[1].set_f_q<FREQUENCY_DIRTY>(cutoff * 1.5f, 1.0f);
    cached_note_ = parameters.note;
    cached_harmonics_param_ = parameters.harmonics;
    cached_timbre_param_ = parameters.timbre;
    cached_morph_lp_ = morph_lp_;
    cached_f0_ = f0;
    cached_cutoff_ = cutoff;
    cache_valid_ = true;
  }
  const float* const harmonics = cached_registration_;
  if (!StringSynthOscillator::RenderFour(cached_tones_, harmonics, out, aux, size, oscillators_))
#else
  float harmonics[kChordNumHarmonics * 2 + 2];
  chords_.set_chord(parameters.harmonics);
  float registration = max(morph_lp_, 0.0f);
  ComputeRegistration(registration, harmonics);
  harmonics[kChordNumHarmonics * 2] = 0.0f;
  f0 = NoteToFrequency(parameters.note) * 0.998f;
  cutoff = 2.2f * f0 * SemitonesToRatio(120.0f * parameters.timbre);
  svf_[0].set_f_q<FREQUENCY_DIRTY>(cutoff, 1.0f);
  svf_[1].set_f_q<FREQUENCY_DIRTY>(cutoff * 1.5f, 1.0f);
#endif
  {
    fill(out, out + size, 0.0f);
    fill(aux, aux + size, 0.0f);
    for (int note = 0; note < kChordNumNotes; ++note) {
      const float note_f0 = f0 * chords_.ratio(note);
      float divide_down_gain = 4.0f - note_f0 * (32.0f * kRateRatio);
      CONSTRAIN(divide_down_gain, 0.0f, 1.0f);
#ifdef TWILL_VITA_NEON
      StringSynthOscillator voice;
      voice.Load(oscillators_, note);
#else
      auto& voice = divide_down_voice_[note];
#endif
      voice.Render(
          note_f0,
          harmonics,
          0.25f * divide_down_gain,
          note & 1 ? aux : out,
          size);
#ifdef TWILL_VITA_NEON
      voice.Store(oscillators_, note);
#endif
    }
  }
  
  // Pass through VCF.

  // Mixdown.
#ifdef TWILL_VITA_NEON
  float pair[Ensemble::kLongestRun][2];
  for (size_t i = 0; i < size; ++i) pair[i][0] = out[i], pair[i][1] = aux[i];
  NaiveSvf::LowPassPair(svf_, pair, static_cast<int>(size), 0.66f, 0.33f);
#else
  for (size_t i = 0; i < size; ++i) {
    const float l = svf_[0].Process<FILTER_MODE_LOW_PASS>(out[i]);
    const float r = svf_[1].Process<FILTER_MODE_LOW_PASS>(aux[i]);
    out[i] = 0.66f * l + 0.33f * r;
    aux[i] = 0.66f * r + 0.33f * l;
  }
#endif

  // Ensemble FX.
  const float amount = fabsf(parameters.timbre - 0.5f) * 2.0f;
  const float depth = 0.35f + 0.65f * parameters.timbre;
  ensemble_.set_amount(amount);
  ensemble_.set_depth(depth);
#ifdef TWILL_VITA_NEON
  ensemble_.ProcessPair(pair, out, aux, static_cast<int>(size));
#else
  ensemble_.Process(out, aux, size);
#endif
}

#ifdef TWILL_VITA_NEON
bool StringMachineEngine::Run(const EngineParameters& p, float* out, int size) {
  const float glide = ScaleCoefficient(0.1f);
  if (!cache_valid_ || p.note != cached_note_ || p.harmonics != cached_harmonics_param_ ||
      p.timbre != cached_timbre_param_ || morph_lp_ != cached_morph_lp_ ||
      morph_lp_ + glide * (p.morph - morph_lp_) != morph_lp_ ||
      !StringSynthOscillator::Settled(cached_tones_, cached_registration_, oscillators_))
    return false;
  float pair[Ensemble::kLongestRun][2];
  StringSynthOscillator::RenderRamps(oscillators_, pair, size);
  NaiveSvf::LowPassPair(svf_, pair, size, 0.66f, 0.33f);
  ensemble_.set_amount(fabsf(p.timbre - 0.5f) * 2.0f);
  ensemble_.set_depth(0.35f + 0.65f * p.timbre);
  ensemble_.ProcessPair(pair, out, nullptr, size);
  return true;
}
#endif

}  // namespace plaits
