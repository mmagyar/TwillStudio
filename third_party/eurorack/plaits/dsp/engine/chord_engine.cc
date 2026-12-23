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
// Chords: wavetable and divide-down organ/string machine.

#include "plaits/dsp/engine/chord_engine.h"

#include <algorithm>

#include "plaits/resources.h"

namespace plaits {

using namespace std;
using namespace stmlib;

void ChordEngine::Init(BufferAllocator* allocator) {
  for (int i = 0; i < kChordNumVoices; ++i) {
    divide_down_voice_[i].Init();
    wavetable_voice_[i].Init();
  }
  chords_.Init(allocator);
  
  morph_lp_ = 0.0f;
  timbre_lp_ = 0.0f;
}

void ChordEngine::Reset() {
  chords_.Reset();
}

const float fade_point[kChordNumVoices] = {
  0.55f, 0.47f, 0.49f, 0.51f, 0.53f
};

const int kRegistrationTableSize = 8;
const float registrations[kRegistrationTableSize][kChordNumHarmonics * 2] = {
  { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f },  // Square
  { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f },  // Saw
  { 0.5f, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f },  // Saw + saw
  { 0.33f, 0.0f, 0.33f, 0.0f, 0.33f, 0.0f },  // Full saw
  { 0.33f, 0.0f, 0.0f, 0.33f, 0.0f, 0.33f },  // Full saw + square hybrid
  { 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.5f },  // Saw + high square harmo
  { 0.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.5f },  // Square + high square harmo
  { 0.0f, 0.1f, 0.1f, 0.0f, 0.2f, 0.6f },  // // Saw+square + high harmo
};

void ChordEngine::ComputeRegistration(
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

#define WAVE(bank, row, column) &wav_integrated_waves[(bank * 64 + row * 8 + column) * 132]

const int16_t* const wavetable[] = {
  WAVE(2, 6, 1),
  WAVE(2, 6, 6),
  WAVE(2, 6, 4),
  WAVE(0, 6, 0),
  WAVE(0, 6, 1),
  WAVE(0, 6, 2),
  WAVE(0, 6, 7),
  WAVE(2, 4, 7),
  WAVE(2, 4, 6),
  WAVE(2, 4, 5),
  WAVE(2, 4, 4),
  WAVE(2, 4, 3),
  WAVE(2, 4, 2),
  WAVE(2, 4, 1),
  WAVE(2, 4, 0),
};

void ChordEngine::Render(
    const EngineParameters& parameters,
    float* out,
    float* aux,
    size_t size,
    bool* already_enveloped) {
  ONE_POLE(morph_lp_, parameters.morph, ScaleCoefficient(0.1f));
  ONE_POLE(timbre_lp_, parameters.timbre, ScaleCoefficient(0.1f));

  chords_.set_chord(parameters.harmonics);

  float harmonics[kChordNumHarmonics * 2 + 2];
  float note_amplitudes[kChordNumVoices];
  float registration = max(1.0f - morph_lp_ * 2.15f, 0.0f);
  
  ComputeRegistration(registration, harmonics);
  harmonics[kChordNumHarmonics * 2] = 0.0f;

  float ratios[kChordNumVoices];
  int aux_note_mask = chords_.ComputeChordInversion(
      timbre_lp_,
      ratios,
      note_amplitudes);
  
  fill(&out[0], &out[size], 0.0f);
  if (aux) fill(&aux[0], &aux[size], 0.0f);
  else aux_note_mask = 0;

  const float f0 = NoteToFrequency(parameters.note) * 0.998f;
  const float waveform = max((morph_lp_ - 0.535f) * 2.15f, 0.0f);
  
#ifdef TWILL_VITA_NEON
  if (!aux && size == 12) {
    WavetableOscillator<128, 15>* wave_voices[kChordNumVoices];
    StringSynthOscillator* saw_voices[kChordNumVoices];
    float wave_frequencies[kChordNumVoices], wave_gains[kChordNumVoices];
    float saw_frequencies[kChordNumVoices], saw_gains[kChordNumVoices];
    int waves = 0, saws = 0;
    for (int note = 0; note < kChordNumVoices; ++note) {
      float wavetable_amount = 50.0f * (morph_lp_ - fade_point[note]);
      CONSTRAIN(wavetable_amount, 0.0f, 1.0f);
      const float note_f0 = f0 * ratios[note];
      const float wave_gain = note_amplitudes[note] * wavetable_amount;
      if (wavetable_amount) {
        if (wave_gain == 0.0f && wavetable_voice_[note].Silent()) {
          wavetable_voice_[note].Skip(note_f0 * 1.004f, waveform, size);
        } else {
          wavetable_voice_[note].Resume(wavetable);
          wave_voices[waves] = &wavetable_voice_[note];
          wave_frequencies[waves] = note_f0 * 1.004f;
          wave_gains[waves++] = wave_gain;
        }
      }
      float divide_down_gain = 4.0f - note_f0 * (32.0f * kRateRatio);
      CONSTRAIN(divide_down_gain, 0.0f, 1.0f);
      const float divide_down_amount = (1.0f - wavetable_amount) * divide_down_gain;
      const float saw_gain = note_amplitudes[note] * divide_down_amount;
      if (!divide_down_amount) continue;
      if (note_f0 > 0.0625f) {
        divide_down_voice_[note].Render(note_f0, harmonics, saw_gain, out, size);
        continue;
      }
      if (saw_gain == 0.0f && divide_down_voice_[note].Silent()) {
        divide_down_voice_[note].Skip(note_f0, size);
        continue;
      }
      saw_voices[saws] = &divide_down_voice_[note];
      saw_frequencies[saws] = note_f0;
      saw_gains[saws++] = saw_gain;
    }
    int first = 0;
    if (waves >= 4) {
      WavetableOscillator<128, 15>::AddFour(wave_voices, wave_frequencies, wave_gains, waveform, wavetable, out);
      first = 4;
    }
    for (int i = first; i < waves; ++i)
      wave_voices[i]->Render(wave_frequencies[i], wave_gains[i], waveform, wavetable, out, size);
    first = 0;
    if (saws >= 4) {
      StringSynthOscillator::AddFour(saw_voices, saw_frequencies, harmonics, saw_gains, out, size);
      first = 4;
    }
    for (int i = first; i < saws; ++i)
      saw_voices[i]->Render(saw_frequencies[i], harmonics, saw_gains[i], out, size);
    return;
  }
#endif

  for (int note = 0; note < kChordNumVoices; ++note) {
    float wavetable_amount = 50.0f * (morph_lp_ - fade_point[note]);
    CONSTRAIN(wavetable_amount, 0.0f, 1.0f);

    float divide_down_amount = 1.0f - wavetable_amount;
    float* destination = (1 << note) & aux_note_mask ? aux : out;
    
    const float note_f0 = f0 * ratios[note];
    float divide_down_gain = 4.0f - note_f0 * (32.0f * kRateRatio);
    CONSTRAIN(divide_down_gain, 0.0f, 1.0f);
    divide_down_amount *= divide_down_gain;
    
    if (wavetable_amount) {
      wavetable_voice_[note].Render(
          note_f0 * 1.004f,
          note_amplitudes[note] * wavetable_amount,
          waveform,
          wavetable,
          destination,
          size);
    }
    
    if (divide_down_amount) {
      divide_down_voice_[note].Render(
          note_f0,
          harmonics,
          note_amplitudes[note] * divide_down_amount,
          destination,
          size);
    }
  }
  
  if (!aux) return;
  for (size_t i = 0; i < size; ++i) {
    out[i] += aux[i];
    aux[i] *= 3.0f;
  }
}

}  // namespace plaits
