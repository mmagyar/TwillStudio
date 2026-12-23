// Building blocks for voices: the amp envelope and the filter and drive every instrument shares
// (design §6, "Instruments"). Real-time safe: no allocation, no locks.
#pragma once
#include <algorithm>
#include <cmath>

#include "engine/Interpolation.h"
#include "model/Project.h"
#include "perf/Counters.h"
#include "stmlib/dsp/filter.h"

namespace twill {

// ADSR with linear attack and exponential decay and release, updated once per block and ramped
// across it.
class Adsr {
 public:
  enum Stage { kIdle, kDuck, kAttack, kDecay, kRelease };
  static constexpr float kDuckSeconds = 0.003f;  // a retriggered note's dip to silence, at most

  void gate_on() { stage_ = kAttack; }
  // Legato: a releasing envelope goes back to its decay/sustain from where it is.
  void resume() {
    if (stage_ == kRelease && force_release_ == 0) stage_ = kDecay;
  }
  void gate_off() {
    if (stage_ != kIdle) stage_ = kRelease;
  }
  void kill(float seconds) {  // a fast release, for chokes and stolen voices
    if (stage_ == kIdle) return;
    stage_ = kRelease;
    force_release_ = seconds;
  }
  void reset() {
    stage_ = kIdle;
    level_ = 0;
    force_release_ = 0;
  }
  // A new note on a sounding voice: attack from zero, after a straight dip from the current level
  // (3 ms from full), so it doesn't click.
  void retrigger() {
    const float was = level_;
    reset();
    if (was > 1e-4f) {
      level_ = was;
      stage_ = kDuck;
    } else {
      stage_ = kAttack;
    }
  }
  bool idle() const { return stage_ == kIdle; }
  float level() const { return level_; }
  float loudest_level() const { return stage_ == kDuck || stage_ == kAttack ? 1.0f : level_; }

  static constexpr float kSilence = 1e-4f;

  // Advances `n` samples; returns the level at the start of the block (ramp from it to level()).
  float advance(const ToneSettings& t, int n, float sample_rate, float silence = kSilence) {
    const float start = level_;
    const float dt = n / sample_rate;
    switch (stage_) {
      case kIdle:
        break;
      case kDuck:
        level_ -= dt / kDuckSeconds;
        if (level_ <= 0) {
          level_ = 0;
          stage_ = kAttack;
        }
        break;
      case kAttack: {
        if (t.attack != attack_input_) {
          attack_input_ = t.attack;
          attack_seconds_ = env_seconds(t.attack);
        }
        level_ += dt / std::max(1e-4f, attack_seconds_);
        if (level_ >= 1) {
          level_ = 1;
          stage_ = kDecay;
        }
        break;
      }
      case kDecay: {
        // Towards the sustain level, about 99% of the way in the decay time.
        if (t.decay != decay_input_) {
          decay_input_ = t.decay;
          decay_seconds_ = env_seconds(t.decay);
        }
        if (decay_seconds_ != decay_exp_seconds_ || dt != decay_exp_dt_) {
          decay_exp_seconds_ = decay_seconds_;
          decay_exp_dt_ = dt;
          decay_k_ = std::exp(-4.6f * dt / decay_seconds_);
        }
        level_ = t.sustain + (level_ - t.sustain) * decay_k_;
        break;
      }
      case kRelease: {
        float seconds;
        if (force_release_ > 0) {
          seconds = force_release_;
        } else {
          if (t.release != release_input_) {
            release_input_ = t.release;
            release_seconds_ = env_seconds(t.release);
          }
          seconds = release_seconds_;
        }
        if (seconds != release_exp_seconds_ || dt != release_exp_dt_) {
          release_exp_seconds_ = seconds;
          release_exp_dt_ = dt;
          release_k_ = std::exp(-4.6f * dt / seconds);
        }
        level_ *= release_k_;
        if (level_ < silence) {
          level_ = 0;
          stage_ = kIdle;
          force_release_ = 0;
        }
        break;
      }
    }
    return start;
  }

 private:
  Stage stage_ = kIdle;
  float level_ = 0;
  float force_release_ = 0;
  float attack_input_ = -1, attack_seconds_ = 0;
  float decay_input_ = -1, decay_seconds_ = 0, decay_exp_seconds_ = 0, decay_exp_dt_ = 0, decay_k_ = 0;
  float release_input_ = -1, release_seconds_ = 0, release_exp_seconds_ = 0, release_exp_dt_ = 0, release_k_ = 0;
};

// tanh, within 0.0001 of it (a [7/6] Pade approximant, which reaches 1 at about 4.97): std::tanh
// costs a voice on a handheld's CPU as much as everything else it does put together.
inline float fast_tanh(float x) {
  const float x2 = x * x;
  const float v = x * (135135.0f + x2 * (17325.0f + x2 * (378.0f + x2))) /
                  (135135.0f + x2 * (62370.0f + x2 * (3150.0f + 28.0f * x2)));
  return std::max(-1.0f, std::min(1.0f, v));
}

struct SvfCoefficients {
  float g = 0;
  float r = 0;
  float h = 0;
};

struct ToneFilterCoefficients {
  FilterType filter = FilterType::Off;
  float cutoff = 0;
  float resonance = 0;
  float hp_cutoff = 0;
  float sample_rate = 0;
  SvfCoefficients svf;
  SvfCoefficients hp;

  bool matches(const ToneSettings& t, float sr) const {
    return filter == t.filter && cutoff == t.cutoff && resonance == t.resonance &&
           hp_cutoff == t.hp_cutoff && sample_rate == sr;
  }
};

inline ToneFilterCoefficients compute_tone_filter(const ToneSettings& t, float sample_rate) {
  ToneFilterCoefficients c;
  c.filter = t.filter;
  c.cutoff = t.cutoff;
  c.resonance = t.resonance;
  c.hp_cutoff = t.hp_cutoff;
  c.sample_rate = sample_rate;
  if (t.filter == FilterType::Off) return c;
  perf::add(perf::kFilterCoefficientEvaluations);
  const float f = std::min(0.45f, cutoff_hz(t.cutoff) / sample_rate);
  if (t.filter == FilterType::LowHighPass) {
    const float hf = std::min(0.45f, cutoff_hz(t.hp_cutoff) / sample_rate);
    stmlib::Svf low;
    low.set_f_q<stmlib::FREQUENCY_FAST>(f, 0.7071f);
    c.svf = SvfCoefficients{low.g(), low.r(), low.h()};
    stmlib::Svf high;
    high.set_f_q<stmlib::FREQUENCY_FAST>(hf, 0.7071f);
    c.hp = SvfCoefficients{high.g(), high.r(), high.h()};
    return c;
  }
  const float q = 0.5f * std::pow(40.0f, t.resonance);
  stmlib::Svf low;
  low.set_f_q<stmlib::FREQUENCY_FAST>(f, q);
  c.svf = SvfCoefficients{low.g(), low.r(), low.h()};
  return c;
}

// Filter (state-variable, 12 dB/octave) and drive, on a stereo pair. Low + high-pass runs a second
// pair of filters after the first, both at a Q of 0.707 (no resonance), so a cutoff left at its end
// leaves its side flat.
class ToneStage {
 public:
  void reset() {
    for (auto& f : svf_) f.Init();
    for (auto& f : hp_) f.Init();
  }
  void apply(const ToneFilterCoefficients& c, const ToneSettings& t) {
    type_ = t.filter;
    if (!drive_ready_ || drive_ != t.drive) {
      drive_ = t.drive;
      drive_ready_ = true;
      if (drive_ > 0.001f) {
        drive_g_ = 1 + drive_ * 9;
        drive_makeup_ = 1.0f / std::tanh(drive_g_);
      }
    }
    if (type_ == FilterType::Off) return;
    for (auto& s : svf_) s.set_g_r_h(c.svf.g, c.svf.r, c.svf.h);
    if (type_ == FilterType::LowHighPass)
      for (auto& s : hp_) s.set_g_r_h(c.hp.g, c.hp.r, c.hp.h);
  }
  void set(const ToneSettings& t, float sample_rate) {
    apply(compute_tone_filter(t, sample_rate), t);
  }
  void process(float* l, float* r, int n) {
    if (type_ != FilterType::Off) {
#ifdef TWILL_VITA_NEON
      if (type_ == FilterType::BandPass)
        filter<stmlib::FILTER_MODE_BAND_PASS_NORMALIZED>(svf_, l, r, n);
      else if (type_ == FilterType::HighPass)
        filter<stmlib::FILTER_MODE_HIGH_PASS>(svf_, l, r, n);
      else
        filter<stmlib::FILTER_MODE_LOW_PASS>(svf_, l, r, n);
      if (type_ == FilterType::LowHighPass)
        filter<stmlib::FILTER_MODE_HIGH_PASS>(hp_, l, r, n);
#else
      for (int i = 0; i < n; ++i) {
        switch (type_) {
          case FilterType::LowPass:
            l[i] = svf_[0].Process<stmlib::FILTER_MODE_LOW_PASS>(l[i]);
            r[i] = svf_[1].Process<stmlib::FILTER_MODE_LOW_PASS>(r[i]);
            break;
          case FilterType::BandPass:
            l[i] = svf_[0].Process<stmlib::FILTER_MODE_BAND_PASS_NORMALIZED>(l[i]);
            r[i] = svf_[1].Process<stmlib::FILTER_MODE_BAND_PASS_NORMALIZED>(r[i]);
            break;
          case FilterType::HighPass:
            l[i] = svf_[0].Process<stmlib::FILTER_MODE_HIGH_PASS>(l[i]);
            r[i] = svf_[1].Process<stmlib::FILTER_MODE_HIGH_PASS>(r[i]);
            break;
          case FilterType::LowHighPass:
            l[i] = hp_[0].Process<stmlib::FILTER_MODE_HIGH_PASS>(svf_[0].Process<stmlib::FILTER_MODE_LOW_PASS>(l[i]));
            r[i] = hp_[1].Process<stmlib::FILTER_MODE_HIGH_PASS>(svf_[1].Process<stmlib::FILTER_MODE_LOW_PASS>(r[i]));
            break;
          case FilterType::Off:
            break;
        }
      }
#endif
    }
    if (drive_ > 0.001f) {
      // Soft clipping, gain-compensated so the level stays about the same as drive goes up.
      const float g = drive_g_;
      const float makeup = drive_makeup_;
      for (int i = 0; i < n; ++i) {
        l[i] = fast_tanh(l[i] * g) * makeup;
        r[i] = fast_tanh(r[i] * g) * makeup;
      }
    }
  }

 private:
#ifdef TWILL_VITA_NEON
  template<stmlib::FilterMode mode>
  static void filter(stmlib::Svf* channels, float* l, float* r, int n) {
    stmlib::SvfPair pair(channels[0], channels[1]);
    for (int i = 0; i < n; ++i) {
      auto signal = pair.Process<mode>(float32x2_t{l[i], r[i]});
      l[i] = signal[0];
      r[i] = signal[1];
    }
  }
#endif
  stmlib::Svf svf_[2];
  stmlib::Svf hp_[2];  // low + high-pass: the high-pass half
  FilterType type_ = FilterType::Off;
  float drive_ = 0;
  float drive_g_ = 0, drive_makeup_ = 0;
  bool drive_ready_ = false;
};

}  // namespace twill
