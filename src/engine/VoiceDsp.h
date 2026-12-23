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
  bool active() const { return type_ != FilterType::Off || drive_ > 0.001f; }
#ifdef TWILL_VITA_NEON
  void process_mono(float* x, int n) {
    if (type_ == FilterType::BandPass)
      filter_mono<stmlib::FILTER_MODE_BAND_PASS_NORMALIZED>(svf_[0], x, n);
    else if (type_ == FilterType::HighPass)
      filter_mono<stmlib::FILTER_MODE_HIGH_PASS>(svf_[0], x, n);
    else if (type_ != FilterType::Off)
      filter_mono<stmlib::FILTER_MODE_LOW_PASS>(svf_[0], x, n);
    if (type_ == FilterType::LowHighPass) filter_mono<stmlib::FILTER_MODE_HIGH_PASS>(hp_[0], x, n);
    if (drive_ > 0.001f) saturate(x, n);
  }

  static void process_group(ToneStage** stages, float** x, int count, int n) {
    if (count == 1) return stages[0]->process_mono(x[0], n);
    stmlib::Svf *svf[4], *hp[4];
    FilterType first[4], second[4];
    bool filters = false, high_passes = false;
    for (int i = 0; i < count; ++i) {
      const bool both = stages[i]->type_ == FilterType::LowHighPass;
      svf[i] = &stages[i]->svf_[0];
      hp[i] = &stages[i]->hp_[0];
      first[i] = both ? FilterType::LowPass : stages[i]->type_;
      second[i] = both ? FilterType::HighPass : FilterType::Off;
      filters |= first[i] != FilterType::Off;
      high_passes |= both;
    }
    if (filters) filter_group(svf, first, x, count, n);
    if (high_passes) filter_group(hp, second, x, count, n);
    int waiting = -1;
    for (int i = 0; i < count; ++i) {
      if (stages[i]->drive_ <= 0.001f) continue;
      if (waiting < 0) {
        waiting = i;
      } else {
        saturate_pair(*stages[waiting], *stages[i], x[waiting], x[i], n);
        waiting = -1;
      }
    }
    if (waiting >= 0) stages[waiting]->saturate(x[waiting], n);
  }
#endif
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
#ifdef TWILL_VITA_NEON
      saturate(l, n);
      saturate(r, n);
#else
      const float g = drive_g_;
      const float makeup = drive_makeup_;
      for (int i = 0; i < n; ++i) {
        l[i] = fast_tanh(l[i] * g) * makeup;
        r[i] = fast_tanh(r[i] * g) * makeup;
      }
#endif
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

  template<stmlib::FilterMode mode>
  static void filter_mono(stmlib::Svf& state, float* x, int n) {
    const float g = state.g(), r = state.r(), h = state.h();
    float band_state = state.band_state(), low_state = state.low_state();
    for (int i = 0; i < n; ++i) {
      const float high = (x[i] - r * band_state - g * band_state - low_state) * h;
      const float band = band_state + g * high;
      band_state = band + g * high;
      const float low = low_state + g * band;
      low_state = low + g * band;
      x[i] = mode == stmlib::FILTER_MODE_HIGH_PASS ? high
             : mode == stmlib::FILTER_MODE_BAND_PASS_NORMALIZED ? band * r : low;
    }
    state.band_state() = band_state;
    state.low_state() = low_state;
  }

  static void transpose(float32x4_t* rows) {
    const auto a = vtrnq_f32(rows[0], rows[1]), b = vtrnq_f32(rows[2], rows[3]);
    rows[0] = vcombine_f32(vget_low_f32(a.val[0]), vget_low_f32(b.val[0]));
    rows[1] = vcombine_f32(vget_low_f32(a.val[1]), vget_low_f32(b.val[1]));
    rows[2] = vcombine_f32(vget_high_f32(a.val[0]), vget_high_f32(b.val[0]));
    rows[3] = vcombine_f32(vget_high_f32(a.val[1]), vget_high_f32(b.val[1]));
  }

  static void filter_group(stmlib::Svf** states, const FilterType* types, float** x, int count, int n) {
    float gains[4] = {}, damping[4] = {}, scales[4] = {}, bands[4] = {}, lows[4] = {};
    float low_mix[4] = {}, band_mix[4] = {}, high_mix[4] = {}, dry_mix[4] = {};
    for (int i = 0; i < count; ++i) {
      bands[i] = states[i]->band_state();
      lows[i] = states[i]->low_state();
      if (types[i] == FilterType::Off) {
        dry_mix[i] = 1;
        continue;
      }
      gains[i] = states[i]->g();
      damping[i] = states[i]->r();
      scales[i] = states[i]->h();
      if (types[i] == FilterType::HighPass) high_mix[i] = 1;
      else if (types[i] == FilterType::BandPass) band_mix[i] = damping[i];
      else low_mix[i] = 1;
    }
    const auto g = vld1q_f32(gains), r = vld1q_f32(damping), h = vld1q_f32(scales);
    const auto low_part = vld1q_f32(low_mix), band_part = vld1q_f32(band_mix);
    const auto high_part = vld1q_f32(high_mix), dry_part = vld1q_f32(dry_mix);
    auto band_state = vld1q_f32(bands), low_state = vld1q_f32(lows);
    for (int at = 0; at < n; at += 4) {
      float32x4_t frames[4] = {};
      for (int i = 0; i < count; ++i) frames[i] = vld1q_f32(x[i] + at);
      transpose(frames);
      for (auto& frame : frames) {
        const auto high =
            vmulq_f32(vsubq_f32(vmlsq_f32(vmlsq_f32(frame, r, band_state), g, band_state), low_state), h);
        const auto band = vmlaq_f32(band_state, g, high);
        band_state = vmlaq_f32(band, g, high);
        const auto low = vmlaq_f32(low_state, g, band);
        low_state = vmlaq_f32(low, g, band);
        frame = vaddq_f32(vmlaq_f32(vmulq_f32(low, low_part), band, band_part),
                          vmlaq_f32(vmulq_f32(high, high_part), frame, dry_part));
      }
      transpose(frames);
      for (int i = 0; i < count; ++i) vst1q_f32(x[i] + at, frames[i]);
    }
    vst1q_f32(bands, band_state);
    vst1q_f32(lows, low_state);
    for (int i = 0; i < count; ++i) {
      states[i]->band_state() = bands[i];
      states[i]->low_state() = lows[i];
    }
  }

  static float32x4_t drive_input(const float* x, float gain) {
    constexpr float kFullScale = 5;
    const auto limit = vdupq_n_f32(kFullScale);
    return vmaxq_f32(vnegq_f32(limit), vminq_f32(limit, vmulq_n_f32(vld1q_f32(x), gain)));
  }

  static void drive_output(float* x, float32x4_t top, float32x4_t inverse, float makeup) {
    const auto one = vdupq_n_f32(1);
    const auto y = vmaxq_f32(vnegq_f32(one), vminq_f32(one, vmulq_f32(top, inverse)));
    vst1q_f32(x, vmulq_n_f32(y, makeup));
  }

  __attribute__((noinline)) static void saturate_pair(const ToneStage& first, const ToneStage& second, float* a, float* b,
                                                      int n) {
    const auto c0 = vdupq_n_f32(135135.0f);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
      const auto xa = drive_input(a + i, first.drive_g_), xb = drive_input(b + i, second.drive_g_);
      const auto qa = vmulq_f32(xa, xa), qb = vmulq_f32(xb, xb);
      auto ta = vaddq_f32(vdupq_n_f32(378.0f), qa), tb = vaddq_f32(vdupq_n_f32(378.0f), qb);
      auto da = vmlaq_n_f32(vdupq_n_f32(3150.0f), qa, 28.0f), db = vmlaq_n_f32(vdupq_n_f32(3150.0f), qb, 28.0f);
      ta = vmlaq_f32(vdupq_n_f32(17325.0f), qa, ta);
      tb = vmlaq_f32(vdupq_n_f32(17325.0f), qb, tb);
      da = vmlaq_f32(vdupq_n_f32(62370.0f), qa, da);
      db = vmlaq_f32(vdupq_n_f32(62370.0f), qb, db);
      ta = vmlaq_f32(c0, qa, ta);
      tb = vmlaq_f32(c0, qb, tb);
      da = vmlaq_f32(c0, qa, da);
      db = vmlaq_f32(c0, qb, db);
      ta = vmulq_f32(xa, ta);
      tb = vmulq_f32(xb, tb);
      auto ia = vrecpeq_f32(da), ib = vrecpeq_f32(db);
      ia = vmulq_f32(ia, vrecpsq_f32(da, ia));
      ib = vmulq_f32(ib, vrecpsq_f32(db, ib));
      ia = vmulq_f32(ia, vrecpsq_f32(da, ia));
      ib = vmulq_f32(ib, vrecpsq_f32(db, ib));
      drive_output(a + i, ta, ia, first.drive_makeup_);
      drive_output(b + i, tb, ib, second.drive_makeup_);
    }
    if (i < n) {
      first.saturate(a + i, n - i);
      second.saturate(b + i, n - i);
    }
  }

  void saturate(float* x, int n) const {
    int i = 0;
    for (; i + 4 <= n; i += 4) {
      const auto in = drive_input(x + i, drive_g_);
      const auto x2 = vmulq_f32(in, in);
      auto top = vaddq_f32(vdupq_n_f32(378.0f), x2);
      top = vmlaq_f32(vdupq_n_f32(17325.0f), x2, top);
      top = vmulq_f32(in, vmlaq_f32(vdupq_n_f32(135135.0f), x2, top));
      auto bottom = vmlaq_n_f32(vdupq_n_f32(3150.0f), x2, 28.0f);
      bottom = vmlaq_f32(vdupq_n_f32(62370.0f), x2, bottom);
      bottom = vmlaq_f32(vdupq_n_f32(135135.0f), x2, bottom);
      auto inverse = vrecpeq_f32(bottom);
      inverse = vmulq_f32(inverse, vrecpsq_f32(bottom, inverse));
      inverse = vmulq_f32(inverse, vrecpsq_f32(bottom, inverse));
      drive_output(x + i, top, inverse, drive_makeup_);
    }
    for (; i < n; ++i) x[i] = fast_tanh(x[i] * drive_g_) * drive_makeup_;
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
