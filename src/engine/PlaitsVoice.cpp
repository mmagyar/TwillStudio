#include "engine/PlaitsVoice.h"

#include "engine/PlaitsDsp.inl"
#include "perf/Counters.h"

namespace twill {

namespace {

// Descriptive names, in Plaits' engine order (third_party/eurorack/plaits/dsp/voice.cc).
const char* const kEngineNames[PlaitsVoice::kNumEngines] = {
    "Analog + filter", "Phase distortion", "6-op FM bank 1", "6-op FM bank 2", "6-op FM bank 3",
    "Wave terrain",    "String machine",   "Chiptune Arp",   "Virtual analog", "Waveshaper",
    "Two-op FM",       "Formant",          "Additive",       "Wavetable",      "Chords",
    "Speech",          "Swarm",            "Filtered noise", "Particles",      "Plucked string",
    "Modal resonator", "Bass drum",        "Snare drum",     "Hi-hat",
};

template <typename Fn>
#if defined(__GNUC__)
__attribute__((always_inline))
#endif
inline auto at_rate(int rate, Fn&& fn) {
  if (rate == PlaitsVoice::kSampleRate) return fn(PlaitsDsp<PlaitsVoice::kSampleRate>{});
  if (rate == 32000) return fn(PlaitsDsp<32000>{});
  return fn(PlaitsDsp<24000>{});
}

}

const char* PlaitsVoice::engine_name(int engine) {
  return engine >= 0 && engine < kNumEngines ? kEngineNames[engine] : "?";
}

PlaitsVoice::PlaitsVoice(int sample_rate) : sample_rate_(supports_rate(sample_rate) ? sample_rate : kSampleRate) {
  at_rate(sample_rate_, [&](auto dsp) { dsp.create(*this); });
}

PlaitsVoice::~PlaitsVoice() {
  at_rate(sample_rate_, [&](auto dsp) { dsp.destroy(*this); });
}

void PlaitsVoice::silence_strings() {
  at_rate(sample_rate_, [&](auto dsp) { dsp.silence_strings(*this); });
}

float PlaitsVoice::loudest_gate_gain() const {
  if (gate_ && (retrigger_ || !rendered_high_)) return 1;
  return at_rate(sample_rate_, [&](auto dsp) { return dsp.loudest_gate_gain(*this); });
}

#ifdef TWILL_VITA_NEON
int PlaitsVoice::string_reject_reason() {
  return at_rate(sample_rate_, [&](auto dsp) { return dsp.string_reject_reason(*this); });
}

bool PlaitsVoice::strings_ready(const MacroParams& p) const {
  return string_warmup_ == 0 && have_params_ && same_synth_params(p, last_params_);
}

bool PlaitsVoice::run_strings(float* dst, int blocks) {
  return at_rate(sample_rate_, [&](auto dsp) { return dsp.run_strings(*this, dst, blocks); });
}

bool PlaitsVoice::run_group(WaveState& waves, PlaitsVoice** voices, int count, int grids, const float* gl,
                            const float* gr, float* (*left)[4], float* (*right)[4], float (*peak)[4], ToneLanes* tone) {
  if (!at_rate(voices[0]->sample_rate_, [&](auto dsp) {
        return dsp.run_group(waves, voices, count, grids, gl, gr, left, right, peak, tone);
      }))
    return false;
  perf::add(perf::kVectorWavetableVoiceBlocks, uint64_t(count) * uint64_t(grids));
  return true;
}

void PlaitsVoice::render_group(WaveState& waves, PlaitsVoice** voices, MacroParams** params,
                               int count, float* gl, float* gr, float* (*left)[4], float* (*right)[4], float (*peak)[4], bool repeat, ToneLanes* tone) {
  perf::add(perf::kVectorWavetableVoiceBlocks, uint64_t(count));
  at_rate(voices[0]->sample_rate_, [&](auto dsp) {
    dsp.render_group(waves, voices, params, count, gl, gr, left, right, peak, repeat, tone);
  });
}
#endif

void PlaitsVoice::render_span(const MacroParams& p, float* out, bool repeat) {
  at_rate(sample_rate_, [&](auto dsp) { dsp.render_span(*this, p, out, nullptr, repeat); });
}

void PlaitsVoice::render_block(const MacroParams& p, bool with_aux) {
  at_rate(sample_rate_, [&](auto dsp) { dsp.render_block(*this, p, with_aux); });
}

void PlaitsVoice::render(const MacroParams& p, float* out, float* aux, int frames) {
  if (frames == kBlockSize && block_pos_ == kBlockSize && out) {
    render_block(p, aux != nullptr);
    for (int i = 0; i < kBlockSize; ++i) out[i] = block_out_[i];
    if (aux)
      for (int i = 0; i < kBlockSize; ++i) aux[i] = block_aux_[i];
    block_pos_ = kBlockSize;
    return;
  }
  for (int i = 0; i < frames; ++i) {
    if (block_pos_ == kBlockSize) render_block(p, aux != nullptr);
    if (out) out[i] = block_out_[block_pos_];
    if (aux) aux[i] = block_aux_[block_pos_];
    ++block_pos_;
  }
}

}  // namespace twill
