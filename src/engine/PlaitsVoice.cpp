#include "engine/PlaitsVoice.h"

#include <cmath>
#include <cstring>
#include <new>

#include "plaits/dsp/voice.h"
#ifdef TWILL_VITA_NEON
#include "engine/WaveGroup.h"
#include "engine/Neon.h"
#endif
#include "perf/Counters.h"
#include "stmlib/utils/buffer_allocator.h"
#include "stmlib/utils/random.h"

namespace twill {

namespace {

// Plaits computes pitch against its hardware's measured clock (plaits::kCorrectedSampleRate,
// 47872.34 Hz). Running at exactly 48 kHz, everything would be this many semitones sharp.
const float kTuningCorrection = 12.0f * std::log2(48000.0f / plaits::kCorrectedSampleRate);

// Descriptive names, in Plaits' engine order (third_party/eurorack/plaits/dsp/voice.cc).
const char* const kEngineNames[PlaitsVoice::kNumEngines] = {
    "Analog + filter", "Phase distortion", "6-op FM bank 1", "6-op FM bank 2", "6-op FM bank 3",
    "Wave terrain",    "String machine",   "Chiptune Arp",   "Virtual analog", "Waveshaper",
    "Two-op FM",       "Formant",          "Additive",       "Wavetable",      "Chords",
    "Speech",          "Swarm",            "Filtered noise", "Particles",      "Plucked string",
    "Modal resonator", "Bass drum",        "Snare drum",     "Hi-hat",
};

}

const char* PlaitsVoice::engine_name(int engine) {
  return engine >= 0 && engine < kNumEngines ? kEngineNames[engine] : "?";
}

PlaitsVoice::PlaitsVoice() {
  // Start from zeroed memory: parts of the DSP read state before writing it, and leftover bytes
  // from earlier allocations would otherwise leak faintly into the sound (and make renders differ
  // from run to run).
  void* mem = ::operator new(sizeof(plaits::Voice));
  std::memset(mem, 0, sizeof(plaits::Voice));
  voice_ = new (mem) plaits::Voice;
  std::memset(buffer_, 0, sizeof buffer_);
  stmlib::BufferAllocator allocator(buffer_, sizeof buffer_);
  voice_->Init(&allocator);
}

PlaitsVoice::~PlaitsVoice() {
  voice_->~Voice();
  ::operator delete(voice_);
}

#ifdef TWILL_VITA_NEON
namespace {

bool same_synth_params(const MacroParams& a, const MacroParams& b) {
  return a.engine == b.engine && a.note == b.note && a.harmonics == b.harmonics && a.timbre == b.timbre &&
         a.morph == b.morph && a.decay == b.decay && a.lpg_colour == b.lpg_colour && a.fm_amount == b.fm_amount &&
         a.timbre_amount == b.timbre_amount && a.morph_amount == b.morph_amount && a.use_lpg == b.use_lpg &&
         a.level == b.level && a.envelope == b.envelope;
}

}

int PlaitsVoice::string_reject_reason() { return voice_->StringRejectReason(); }
bool PlaitsVoice::strings_ready(const MacroParams& p) const {
  return string_warmup_ == 0 && have_params_ && same_synth_params(p, last_params_);
}
bool PlaitsVoice::run_strings(float* dst, int blocks) {
  static_assert(kStringBlocks == plaits::StringEngine::kRunBlocks);
  static_assert(kStringWarmup > plaits::kTriggerDelay + 1);
  if (blocks < 1 || blocks > kStringBlocks || string_warmup_ != 0) return false;
  if (!voice_->RunStrings(gate_ ? 1.0f : 0.0f, dst, blocks)) return false;
  rendered_high_ = gate_;
  return true;
}

void PlaitsVoice::render_group(plaits::WaveGroup& waves, PlaitsVoice** voices, MacroParams** params,
                               int count, float* gl, float* gr, float** left, float** right,
                               float* peak, bool repeat) {
  plaits::WaveInput pending[4];
  plaits::Voice* active[4];
  for (int i = 0; i < count; ++i) {
    voices[i]->render_span(*params[i], nullptr, &pending[i], repeat);
    active[i] = voices[i]->voice_;
  }
  perf::add(perf::kVectorWavetableVoiceBlocks, uint64_t(count));
  if (count == 4) waves.render<4>(active, pending, gl, gr, left, right, peak);
  else if (count == 3) waves.render<3>(active, pending, gl, gr, left, right, peak);
  else if (count == 2) waves.render<2>(active, pending, gl, gr, left, right, peak);
  else waves.render<1>(active, pending, gl, gr, left, right, peak);
}
#endif

void PlaitsVoice::render_span(const MacroParams& p, float* out, plaits::WaveInput* pending, bool repeat) {
#ifdef TWILL_VITA_NEON
  if (p.engine == 19) {
    if (!have_params_ || !same_synth_params(p, last_params_)) {
      last_params_ = p;
      have_params_ = true;
      string_warmup_ = kStringWarmup;
    }
    if (string_warmup_ > 0) --string_warmup_;
  } else if (have_params_) {
    have_params_ = false;
    string_warmup_ = 0;
  }
#endif
  rendered_high_ = gate_ && !retrigger_;
  retrigger_ = false;
  const float trigger = rendered_high_ ? 1.0f : 0.0f;
  plaits::Voice::Frame frames[kBlockSize];
  if (repeat && p.fm_amount == 0 && p.timbre_amount == 0 && p.morph_amount == 0) {
    voice_->ContinueMain(trigger, frames, pending);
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
    if (restart_arp_) {
      voice_->chiptune_engine().restart_arpeggio();
      restart_arp_ = false;
    }
    plaits::Modulations mod = {};
    mod.trigger_patched = true;
    mod.trigger = trigger;
    mod.level = 1;
    voice_->Render(patch, mod, frames, kBlockSize, &rng_, pending);
  }
  if (pending) return;
#ifdef TWILL_VITA_NEON
  neon::unpack(frames, out, nullptr, kBlockSize);
#else
  for (int i = 0; i < kBlockSize; ++i) out[i] = frames[i].out * (1.0f / 32768.0f);
#endif
}

void PlaitsVoice::render_block(const MacroParams& p) {
#ifdef TWILL_VITA_NEON
  if (p.engine != 19) {
    if (have_params_) {
      have_params_ = false;
      string_warmup_ = 0;
    }
  } else if (!have_params_ || !same_synth_params(p, last_params_)) {
    have_params_ = false;
    string_warmup_ = 0;
  }
#endif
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
  if (restart_arp_) {
    voice_->chiptune_engine().restart_arpeggio();
    restart_arp_ = false;
  }
  if (p.engine == 7 && p.arp_step > 0 && gate_) {
    arp_pos_ += kBlockSize;
    if (arp_pos_ >= p.arp_step) {
      arp_pos_ = std::fmod(arp_pos_, p.arp_step);
      retrigger_ = true;
    }
  }

  plaits::Modulations mod = {};
  mod.trigger_patched = true;
  mod.trigger = gate_ && !retrigger_ ? 1.0f : 0.0f;
  retrigger_ = false;
  const bool was_high = rendered_high_;
  rendered_high_ = mod.trigger > 0;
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
  stmlib::Random::Seed(rng_);  // this voice's generator, on this thread
  voice_->Render(patch, mod, frames, kBlockSize);
  rng_ = stmlib::Random::state();
  // Triggered, the chiptune engine makes its own envelope and passes the low-pass gate by, and that
  // envelope only shapes each arpeggio step (with the timbre amount; at 0 it holds): left alone a
  // note would never end. So under the gate setting the gate's part is played here: each trigger
  // (a note, or an arpeggio step) rises to full in a millisecond, without a click, then dies away
  // as the other engines do under the gate, held or not: to -60 dB in about 0.9 s at a decay of
  // 0.25, 2 s at 0.5, 5.5 s at 0.75 and 14 s at 1.
  float from = 1, to = 1;
  if (p.engine == 7 && p.use_lpg) {
    if (mod.trigger > 0 && !was_high) chip_attack_ = true;
    from = chip_env_;
    if (chip_attack_) {
      chip_env_ += kBlockSize / (0.001f * kSampleRate);
      if (chip_env_ >= 1) chip_env_ = 1, chip_attack_ = false;
    } else {
      const float t60 = 0.35f * std::pow(10.0f, 1.6f * p.decay);
      chip_env_ *= std::exp(-6.9f * kBlockSize / (t60 * kSampleRate));
      if (chip_env_ < 1e-5f) chip_env_ = 0;
    }
    to = chip_env_;
  }
#ifdef TWILL_VITA_NEON
  if (from == 1 && to == 1) {
    neon::unpack(frames, block_out_, block_aux_, kBlockSize);
    block_pos_ = 0;
    return;
  }
#endif
  for (int i = 0; i < kBlockSize; ++i) {
    const float g = from + (to - from) * float(i + 1) / kBlockSize;
    block_out_[i] = frames[i].out * (g / 32768.0f);
    block_aux_[i] = frames[i].aux * (g / 32768.0f);
  }
  block_pos_ = 0;
}

void PlaitsVoice::render(const MacroParams& p, float* out, float* aux, int frames) {
  if (frames == kBlockSize && block_pos_ == kBlockSize && out && aux) {
    render_block(p);
    for (int i = 0; i < kBlockSize; ++i) {
      out[i] = block_out_[i];
      aux[i] = block_aux_[i];
    }
    block_pos_ = kBlockSize;
    return;
  }
  for (int i = 0; i < frames; ++i) {
    if (block_pos_ == kBlockSize) render_block(p);
    if (out) out[i] = block_out_[block_pos_];
    if (aux) aux[i] = block_aux_[block_pos_];
    ++block_pos_;
  }
}

}  // namespace twill
