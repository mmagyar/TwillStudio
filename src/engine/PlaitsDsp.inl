#include "engine/PlaitsDsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

#include "plaits/dsp/voice.h"
#ifdef TWILL_VITA_NEON
#include "engine/WaveGroup.h"
#include "engine/Neon.h"
#endif
#include "stmlib/utils/buffer_allocator.h"
#include "stmlib/utils/random.h"

namespace twill {

namespace {

// Plaits computes pitch against its hardware's measured clock (plaits::kCorrectedSampleRate,
// 47872.34 Hz). Running at exactly 48 kHz, everything would be this many semitones sharp.
const float kTuningCorrection = 12.0f * std::log2(plaits::kSampleRate / plaits::kCorrectedSampleRate);

plaits::Voice& dsp(void* voice) { return *static_cast<plaits::Voice*>(voice); }

}

template <int Rate>
void PlaitsDsp<Rate>::create(PlaitsVoice& v) {
  static_assert(Rate == PLAITS_SAMPLE_RATE);
  // Start from zeroed memory: parts of the DSP read state before writing it, and leftover bytes
  // from earlier allocations would otherwise leak faintly into the sound (and make renders differ
  // from run to run).
  void* mem = ::operator new(sizeof(plaits::Voice));
  std::memset(mem, 0, sizeof(plaits::Voice));
  v.voice_ = new (mem) plaits::Voice;
  std::memset(v.buffer_, 0, sizeof v.buffer_);
  stmlib::BufferAllocator allocator(v.buffer_, sizeof v.buffer_);
  dsp(v.voice_).Init(&allocator);
}

template <int Rate>
void PlaitsDsp<Rate>::destroy(PlaitsVoice& v) {
  dsp(v.voice_).~Voice();
  ::operator delete(v.voice_);
}

template <int Rate>
void PlaitsDsp<Rate>::silence_strings(PlaitsVoice& v) {
  dsp(v.voice_).SilenceStrings();
}

template <int Rate>
float PlaitsDsp<Rate>::loudest_gate_gain(const PlaitsVoice& v) {
  return dsp(v.voice_).loudest_gate_gain();
}

#ifdef TWILL_VITA_NEON
template <int Rate>
int PlaitsDsp<Rate>::string_reject_reason(const PlaitsVoice& v) {
  return dsp(v.voice_).StringRejectReason();
}

template <int Rate>
bool PlaitsDsp<Rate>::run_strings(PlaitsVoice& v, float* dst, int blocks) {
  static_assert(PlaitsVoice::kStringBlocks == plaits::StringEngine::kRunBlocks);
  static_assert(PlaitsVoice::kStringWarmup > plaits::kTriggerDelay + 1);
  if (blocks < 1 || blocks > PlaitsVoice::kStringBlocks || v.string_warmup_ != 0) return false;
  plaits::Voice& voice = dsp(v.voice_);
  const float trigger = v.gate_ ? 1.0f : 0.0f;
  if (voice.active_engine() == 19 ? !voice.RunStrings(trigger, dst, blocks) : !voice.RunGated(trigger, dst, blocks))
    return false;
  v.rendered_high_ = v.gate_;
  return true;
}

template <int Rate>
bool PlaitsDsp<Rate>::run_group(WaveState& state, PlaitsVoice** voices, int count, int grids, const float* gl,
                                const float* gr, float* (*left)[4], float* (*right)[4], float (*peak)[4], ToneLanes* tone) {
  auto& waves = static_cast<plaits::WaveGroup&>(state);
  static_assert(PlaitsVoice::kWaveBlocks == WaveState::kRunBlocks);
  if (!waves.cached || !waves.unmodulated) return false;
  plaits::Voice* active[4];
  for (int i = 0; i < count; ++i) {
    const PlaitsVoice& v = *voices[i];
    active[i] = &dsp(v.voice_);
    if (v.retrigger_ || v.rendered_high_ != v.gate_ || !active[i]->TriggerSettled(v.gate_ ? 1.0f : 0.0f))
      return false;
  }
  if (count == 4) waves.template run<4>(active, grids, gl, gr, left, right, peak, tone);
  else if (count == 3) waves.template run<3>(active, grids, gl, gr, left, right, peak, tone);
  else if (count == 2) waves.template run<2>(active, grids, gl, gr, left, right, peak, tone);
  else waves.template run<1>(active, grids, gl, gr, left, right, peak, tone);
  return true;
}

template <int Rate>
void PlaitsDsp<Rate>::render_group(WaveState& state, PlaitsVoice** voices, MacroParams** params, int count,
                                   float* gl, float* gr, float* (*left)[4], float* (*right)[4], float (*peak)[4], bool repeat, ToneLanes* tone) {
  auto& waves = static_cast<plaits::WaveGroup&>(state);
  plaits::WaveInput pending[4];
  plaits::Voice* active[4];
  for (int i = 0; i < count; ++i) {
    render_span(*voices[i], *params[i], nullptr, &pending[i], repeat);
    active[i] = &dsp(voices[i]->voice_);
  }
  if (count == 4) waves.template render<4>(active, pending, gl, gr, left, right, peak, tone);
  else if (count == 3) waves.template render<3>(active, pending, gl, gr, left, right, peak, tone);
  else if (count == 2) waves.template render<2>(active, pending, gl, gr, left, right, peak, tone);
  else waves.template render<1>(active, pending, gl, gr, left, right, peak, tone);
}
#endif

template <int Rate>
void PlaitsDsp<Rate>::render_span(PlaitsVoice& v, const MacroParams& p, float* out, void* wave_input, bool repeat) {
  constexpr int kBlockSize = PlaitsVoice::kBlockSize;
  auto* pending = static_cast<plaits::WaveInput*>(wave_input);
#ifdef TWILL_VITA_NEON
  if (runs_ahead(p.engine)) {
    if (!v.have_params_ || !same_synth_params(p, v.last_params_)) {
      MacroParams shaped = v.last_params_;
      shaped.timbre = p.timbre;
      shaped.morph = p.morph;
      const bool shape_only = v.have_params_ && same_synth_params(p, shaped);
      v.last_params_ = p;
      v.have_params_ = true;
      v.string_warmup_ = shape_only ? std::max(v.string_warmup_, PlaitsVoice::kShapeWarmup) : PlaitsVoice::kStringWarmup;
    }
    if (v.string_warmup_ > 0) --v.string_warmup_;
  } else if (v.have_params_) {
    v.have_params_ = false;
    v.string_warmup_ = 0;
  }
#endif
  v.rendered_high_ = v.gate_ && !v.retrigger_;
  v.retrigger_ = false;
  const float trigger = v.rendered_high_ ? 1.0f : 0.0f;
  plaits::Voice& voice = dsp(v.voice_);
  plaits::Voice::Frame frames[kBlockSize];
  const bool shared_random = !pending && p.engine != 19;
  if (shared_random) stmlib::Random::Seed(v.rng_);
  if (repeat && p.fm_amount == 0 && p.timbre_amount == 0 && p.morph_amount == 0) {
    voice.ContinueMain(trigger, frames, pending);
  } else {
    plaits::Patch patch = {};
    patch.note = p.note - kTuningCorrection;
    patch.harmonics = p.harmonics;
    patch.timbre = p.timbre;
    patch.morph = p.morph;
    patch.frequency_modulation_amount = p.fm_amount;
    patch.timbre_modulation_amount = p.timbre_amount;
    patch.morph_modulation_amount = p.morph_amount;
    patch.engine = p.engine;
    patch.decay = p.decay;
    patch.lpg_colour = p.lpg_colour;
    if (v.restart_arp_) {
      voice.chiptune_engine().restart_arpeggio();
      v.restart_arp_ = false;
    }
    plaits::Modulations mod = {};
    mod.trigger_patched = true;
    mod.trigger = trigger;
    mod.level = 1;
    voice.Render(patch, mod, frames, kBlockSize, &v.rng_, pending);
  }
  if (pending) return;
  if (shared_random) v.rng_ = stmlib::Random::state();
#ifdef TWILL_VITA_NEON
  neon::unpack(frames, out, nullptr, kBlockSize);
#else
  for (int i = 0; i < kBlockSize; ++i) out[i] = frames[i].out * (1.0f / 32768.0f);
#endif
}

template <int Rate>
void PlaitsDsp<Rate>::render_block(PlaitsVoice& v, const MacroParams& p, bool with_aux) {
  constexpr int kBlockSize = PlaitsVoice::kBlockSize;
#ifdef TWILL_VITA_NEON
  if (!runs_ahead(p.engine)) {
    if (v.have_params_) {
      v.have_params_ = false;
      v.string_warmup_ = 0;
    }
  } else if (!v.have_params_ || !same_synth_params(p, v.last_params_)) {
    v.have_params_ = false;
    v.string_warmup_ = 0;
  }
#endif
  plaits::Voice& voice = dsp(v.voice_);
  plaits::Patch patch = {};
  patch.note = p.note - kTuningCorrection;
  patch.harmonics = p.harmonics;
  patch.timbre = p.timbre;
  patch.morph = p.morph;
  patch.frequency_modulation_amount = p.fm_amount;
  patch.timbre_modulation_amount = p.timbre_amount;
  patch.morph_modulation_amount = p.morph_amount;
  patch.engine = p.engine;
  patch.decay = p.decay;
  patch.lpg_colour = p.lpg_colour;

  // The chiptune engine steps its arpeggio at each trigger: while a note is held, a new edge every
  // arp_step samples (the gate dropped for one block, as for a retriggered note).
  if (v.restart_arp_) {
    voice.chiptune_engine().restart_arpeggio();
    v.restart_arp_ = false;
  }
  if (p.engine == 7 && p.arp_step > 0 && v.gate_) {
    v.arp_pos_ += kBlockSize;
    if (v.arp_pos_ >= p.arp_step) {
      v.arp_pos_ = std::fmod(v.arp_pos_, p.arp_step);
      v.retrigger_ = true;
    }
  }

  plaits::Modulations mod = {};
  mod.trigger_patched = true;
  mod.trigger = v.gate_ && !v.retrigger_ ? 1.0f : 0.0f;
  v.retrigger_ = false;
  const bool was_high = v.rendered_high_;
  v.rendered_high_ = mod.trigger > 0;
  mod.level_patched = !p.use_lpg;
  mod.level = p.level;
  if (!p.use_lpg) {
    // The ADSR in place of the internal envelope, as if patched into the FM, timbre and morph
    // inputs; the frequency one curved and scaled like the internal envelope (squared, 48 semitones).
    // Two engines use those amounts for something else, kept as they are: speech's FM and morph
    // amounts (prosody and speed) and chiptune's timbre amount (its own envelope's shape).
    const float e = p.envelope;
    if (p.engine != 15) {
      mod.frequency_patched = mod.morph_patched = true;
      mod.frequency = e * e * 48.0f;
      mod.morph = e;
    }
    if (p.engine != 7) {
      mod.timbre_patched = true;
      mod.timbre = e;
    }
  }

  plaits::Voice::Frame frames[kBlockSize];
  stmlib::Random::Seed(v.rng_);  // this voice's generator, on this thread
#ifdef TWILL_VITA_NEON
  const bool main_only = !with_aux;
  if (main_only) std::memset(frames, 0, sizeof frames);
#else
  (void)with_aux;
  constexpr bool main_only = false;
#endif
  voice.Render(patch, mod, frames, kBlockSize, nullptr, nullptr, main_only);
  v.rng_ = stmlib::Random::state();
  // Triggered, the chiptune engine makes its own envelope and passes the low-pass gate by, and that
  // envelope only shapes each arpeggio step (with the timbre amount; at 0 it holds): left alone a
  // note would never end. So under the gate setting the gate's part is played here: each trigger
  // (a note, or an arpeggio step) rises to full in a millisecond, without a click, then dies away
  // as the other engines do under the gate, held or not: to -60 dB in about 0.9 s at a decay of
  // 0.25, 2 s at 0.5, 5.5 s at 0.75 and 14 s at 1.
  float from = 1, to = 1;
  if (p.engine == 7 && p.use_lpg) {
    if (mod.trigger > 0 && !was_high) v.chip_attack_ = true;
    from = v.chip_env_;
    if (v.chip_attack_) {
      v.chip_env_ += kBlockSize / (0.001f * Rate);
      if (v.chip_env_ >= 1) v.chip_env_ = 1, v.chip_attack_ = false;
    } else {
      const float t60 = 0.35f * std::pow(10.0f, 1.6f * p.decay);
      v.chip_env_ *= std::exp(-6.9f * kBlockSize / (t60 * Rate));
      if (v.chip_env_ < 1e-5f) v.chip_env_ = 0;
    }
    to = v.chip_env_;
  }
#ifdef TWILL_VITA_NEON
  if (from == 1 && to == 1) {
    neon::unpack(frames, v.block_out_, v.block_aux_, kBlockSize);
    v.block_pos_ = 0;
    return;
  }
#endif
  for (int i = 0; i < kBlockSize; ++i) {
    const float g = from + (to - from) * float(i + 1) / kBlockSize;
    v.block_out_[i] = frames[i].out * (g / 32768.0f);
    v.block_aux_[i] = frames[i].aux * (g / 32768.0f);
  }
  v.block_pos_ = 0;
}

}
