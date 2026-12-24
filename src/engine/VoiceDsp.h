// Building blocks for voices: the amp envelope and the filter and drive every instrument shares
// (design §6, "Instruments"). Real-time safe: no allocation, no locks.
#pragma once
#include <algorithm>
#include <cmath>

#include "engine/Interpolation.h"
#ifdef TWILL_VITA_NEON
#include "engine/Neon.h"
#endif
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
  bool releasing() const { return stage_ == kRelease; }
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
#ifdef TWILL_VITA_NEON
  friend class ToneLanes;
#endif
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
      driven_ = drive_ > 0.001f;
      quiet_gain_ = driven_ ? drive_g_ * drive_makeup_ : 1.0f;
    }
    if (type_ == FilterType::Off) return;
    if (c.svf.r != damping_) {
      damping_ = c.svf.r;
      resonance_gain_ = damping_ > 0 ? std::max(1.0f, 1 / damping_) : 1.0f;
    }
    for (auto& s : svf_) s.set_g_r_h(c.svf.g, c.svf.r, c.svf.h);
    if (type_ == FilterType::LowHighPass)
      for (auto& s : hp_) s.set_g_r_h(c.hp.g, c.hp.r, c.hp.h);
  }
  void set(const ToneSettings& t, float sample_rate) {
    apply(compute_tone_filter(t, sample_rate), t);
  }
  bool active() const { return type_ != FilterType::Off || driven(); }
  bool driven() const { return driven_; }
  float quiet_gain() const { return quiet_gain_; }
  bool resonates() const { return type_ == FilterType::LowPass || type_ == FilterType::HighPass; }
  float resonance_gain() const { return resonates() ? resonance_gain_ : 1.0f; }
  float ringing(int channels) {
    if (type_ == FilterType::Off) return 0;
    float loudest = 0;
    for (int i = 0; i < channels; ++i) {
      loudest = std::max({loudest, std::fabs(svf_[i].band_state()), std::fabs(svf_[i].low_state())});
      if (type_ == FilterType::LowHighPass)
        loudest = std::max({loudest, std::fabs(hp_[i].band_state()), std::fabs(hp_[i].low_state())});
    }
    return loudest;
  }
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
    const auto c = steps(state.g(), state.r(), state.h(), mode);
    const float aa = c.band[0], ab = c.band[1], ac = c.band[2], ba = c.low[0], bb = c.low[1], bc = c.low[2];
    const float ca = c.in[0], cb = c.in[1], cc = c.in[2];
    float band = state.band_state(), low = 0.5f * state.low_state();
    using neon::apart;
#pragma GCC unroll 4
    for (int i = 0; i < n; ++i) {
      const float in = x[i];
      const float a = apart(band * aa), b = apart(low * ba), c = apart(band * ab), d = apart(low * bb);
      const float e = apart(band * ac), g = apart(low * bc);
      const float h = apart(in * ca), k = apart(in * cb), m = apart(in * cc);
      band = apart(a + b) + h;
      low = apart(c + d) + k;
      x[i] = apart(e + g) + m;
    }
    state.band_state() = band;
    state.low_state() = 2.0f * low;
  }

  struct Steps {
    float band[3], low[3], in[3];
  };

  static Steps steps(float g, float r, float h, stmlib::FilterMode mode) {
    const float gh = g * h, keep = 1 - gh * (g + r);
    Steps c = {{2 * keep - 1, g * keep, 0}, {-4 * gh, 1 - 2 * g * gh, 0}, {2 * gh, g * gh, 0}};
    if (mode == stmlib::FILTER_MODE_HIGH_PASS) {
      c.band[2] = -h * (g + r), c.low[2] = -2 * h, c.in[2] = h;
    } else if (mode == stmlib::FILTER_MODE_BAND_PASS_NORMALIZED) {
      c.band[2] = keep * r, c.low[2] = -2 * gh * r, c.in[2] = gh * r;
    } else {
      c.band[2] = g * keep, c.low[2] = 2 - 2 * g * gh, c.in[2] = g * gh;
    }
    return c;
  }

  static constexpr float kTanhScale = 28;

  __attribute__((noinline)) static void drive(float* x, int quads, float32x4_t gain, float32x4_t makeup) {
    constexpr float kFullScale = 4.9704f;
    const float32x4_t top = vdupq_n_f32(kFullScale), a = vdupq_n_f32(378.0f), b = vdupq_n_f32(17325.0f);
    const float32x4_t c = vdupq_n_f32(135135.0f), d = vdupq_n_f32(3150.0f / kTanhScale);
    const float32x4_t e = vdupq_n_f32(62370.0f / kTanhScale), f = vdupq_n_f32(135135.0f / kTanhScale);
    const float32x4_t bottom = vnegq_f32(top);
    using neon::apart;
    for (; quads >= 2; quads -= 2, x += 8) {
      float32x4_t p = apart(vmulq_f32(vld1q_f32(x), gain)), q = apart(vmulq_f32(vld1q_f32(x + 4), gain));
      p = vminq_f32(p, top), q = vminq_f32(q, top);
      p = vmaxq_f32(p, bottom), q = vmaxq_f32(q, bottom);
      const float32x4_t pp = apart(vmulq_f32(p, p)), qq = apart(vmulq_f32(q, q));
      float32x4_t t = vaddq_f32(pp, a), u = vaddq_f32(qq, a), v = vaddq_f32(pp, d), w = vaddq_f32(qq, d);
      t = apart(vmulq_f32(t, pp)), u = apart(vmulq_f32(u, qq));
      v = apart(vmulq_f32(v, pp)), w = apart(vmulq_f32(w, qq));
      t = vaddq_f32(t, b), u = vaddq_f32(u, b), v = vaddq_f32(v, e), w = vaddq_f32(w, e);
      t = apart(vmulq_f32(t, pp)), u = apart(vmulq_f32(u, qq));
      v = apart(vmulq_f32(v, pp)), w = apart(vmulq_f32(w, qq));
      t = vaddq_f32(t, c), u = vaddq_f32(u, c), v = vaddq_f32(v, f), w = vaddq_f32(w, f);
      p = vmulq_f32(p, makeup), q = vmulq_f32(q, makeup);
      t = vmulq_f32(t, p), u = vmulq_f32(u, q);
      float32x4_t g = vrecpeq_f32(v), h = vrecpeq_f32(w);
      g = vmulq_f32(g, vrecpsq_f32(v, g)), h = vmulq_f32(h, vrecpsq_f32(w, h));
      g = vmulq_f32(g, vrecpsq_f32(v, g)), h = vmulq_f32(h, vrecpsq_f32(w, h));
      vst1q_f32(x, vmulq_f32(t, g));
      vst1q_f32(x + 4, vmulq_f32(u, h));
    }
    if (!quads) return;
    const float32x4_t p = vmaxq_f32(vminq_f32(apart(vmulq_f32(vld1q_f32(x), gain)), top), bottom);
    const float32x4_t pp = apart(vmulq_f32(p, p));
    float32x4_t t = apart(vmulq_f32(vaddq_f32(pp, a), pp)), v = apart(vmulq_f32(vaddq_f32(pp, d), pp));
    t = apart(vmulq_f32(vaddq_f32(t, b), pp)), v = apart(vmulq_f32(vaddq_f32(v, e), pp));
    t = vmulq_f32(vaddq_f32(t, c), vmulq_f32(p, makeup)), v = vaddq_f32(v, f);
    float32x4_t g = vrecpeq_f32(v);
    g = vmulq_f32(g, vrecpsq_f32(v, g));
    g = vmulq_f32(g, vrecpsq_f32(v, g));
    vst1q_f32(x, vmulq_f32(t, g));
  }

  void saturate(float* x, int n) const {
    const float32x4_t gain = vdupq_n_f32(drive_g_), makeup = vdupq_n_f32(drive_makeup_ / kTanhScale);
    const int whole = n & ~3;
    if (whole) drive(x, whole / 4, gain, makeup);
    if (whole == n) return;
    float rest[4] = {};
    std::copy(x + whole, x + n, rest);
    drive(rest, 1, gain, makeup);
    std::copy(rest, rest + n - whole, x + whole);
  }
#endif
  stmlib::Svf svf_[2];
  stmlib::Svf hp_[2];  // low + high-pass: the high-pass half
  FilterType type_ = FilterType::Off;
  float drive_ = 0;
  float drive_g_ = 0, drive_makeup_ = 0;
  float quiet_gain_ = 1;
  float damping_ = 0, resonance_gain_ = 1;
  bool driven_ = false;
  bool drive_ready_ = false;
};

#ifdef TWILL_VITA_NEON
class ToneLanes {
 public:
  ToneLanes(ToneStage* const* stages, int count) : stages_(stages), count_(count) {
    float gain[4] = {1, 1, 1, 1}, makeup[4] = {};
    uint32_t driven[4] = {};
    for (int i = 0; i < count; ++i) {
      ToneStage& s = *stages[i];
      const bool both = s.type_ == FilterType::LowHighPass;
      load(first_, i, s.svf_[0], both ? FilterType::LowPass : s.type_);
      load(second_, i, s.hp_[0], both ? FilterType::HighPass : FilterType::Off);
      if (s.drive_ <= 0.001f) continue;
      gain[i] = s.drive_g_;
      makeup[i] = s.drive_makeup_ / ToneStage::kTanhScale;
      driven[i] = UINT32_MAX;
      ++drives_;
    }
    gain_ = vld1q_f32(gain);
    makeup_ = vld1q_f32(makeup);
    driven_ = vld1q_u32(driven);
  }

  void process(float (*x)[4], int frames) {
    if (first_.used) filter(first_, x, frames);
    if (second_.used) filter(second_, x, frames);
    if (drives_ == 0) return;
    if (drives_ == count_) return ToneStage::drive(x[0], frames, gain_, makeup_);
    float wet[kChunk][4];
    for (int at = 0; at < frames; at += kChunk) {
      const int n = std::min(kChunk, frames - at);
      std::copy(x[at], x[at] + 4 * n, wet[0]);
      ToneStage::drive(wet[0], n, gain_, makeup_);
      for (int i = 0; i < n; ++i)
        vst1q_f32(x[at + i], vbslq_f32(driven_, vld1q_f32(wet[i]), vld1q_f32(x[at + i])));
    }
  }

  void store() const {
    for (int i = 0; i < count_; ++i) {
      if (first_.used) store(first_, i, stages_[i]->svf_[0]);
      if (second_.used) store(second_, i, stages_[i]->hp_[0]);
    }
  }

 private:
  static constexpr int kChunk = 12;

  struct Filter {
    alignas(16) float band[3][4] = {{-1, -1, -1, -1}}, low[3][4] = {{}, {1, 1, 1, 1}}, in[3][4] = {{}, {}, {1, 1, 1, 1}};
    alignas(16) float states[2][4] = {};
    bool used = false;
  };

  static void load(Filter& f, int lane, stmlib::Svf& svf, FilterType type) {
    if (type == FilterType::Off) return;
    const auto c = ToneStage::steps(svf.g(), svf.r(), svf.h(),
                                    type == FilterType::HighPass   ? stmlib::FILTER_MODE_HIGH_PASS
                                    : type == FilterType::BandPass ? stmlib::FILTER_MODE_BAND_PASS_NORMALIZED
                                                                   : stmlib::FILTER_MODE_LOW_PASS);
    for (int i = 0; i < 3; ++i) f.band[i][lane] = c.band[i], f.low[i][lane] = c.low[i], f.in[i][lane] = c.in[i];
    f.states[0][lane] = svf.band_state();
    f.states[1][lane] = 0.5f * svf.low_state();
    f.used = true;
  }

  static void store(const Filter& f, int lane, stmlib::Svf& svf) {
    svf.band_state() = f.states[0][lane];
    svf.low_state() = 2.0f * f.states[1][lane];
  }

  __attribute__((noinline)) static void filter(Filter& f, float (*x)[4], int frames) {
    using neon::apart;
    const float32x4_t aa = vld1q_f32(f.band[0]), ab = vld1q_f32(f.band[1]), ac = vld1q_f32(f.band[2]);
    const float32x4_t ba = vld1q_f32(f.low[0]), bb = vld1q_f32(f.low[1]), bc = vld1q_f32(f.low[2]);
    const float32x4_t ca = vld1q_f32(f.in[0]), cb = vld1q_f32(f.in[1]), cc = vld1q_f32(f.in[2]);
    float32x4_t band = vld1q_f32(f.states[0]), low = vld1q_f32(f.states[1]);
    do {
      const float32x4_t in = vld1q_f32(x[0]);
      const float32x4_t a = apart(vmulq_f32(band, aa)), b = apart(vmulq_f32(low, ba));
      const float32x4_t c = apart(vmulq_f32(band, ab)), d = apart(vmulq_f32(low, bb));
      const float32x4_t e = apart(vmulq_f32(band, ac)), g = apart(vmulq_f32(low, bc));
      const float32x4_t h = apart(vmulq_f32(in, ca)), i = apart(vmulq_f32(in, cb)), j = apart(vmulq_f32(in, cc));
      band = vaddq_f32(vaddq_f32(a, b), h);
      low = vaddq_f32(vaddq_f32(c, d), i);
      vst1q_f32(x[0], vaddq_f32(vaddq_f32(e, g), j));
      ++x;
    } while (--frames);
    vst1q_f32(f.states[0], band);
    vst1q_f32(f.states[1], low);
  }

  ToneStage* const* stages_;
  int count_, drives_ = 0;
  Filter first_, second_;
  float32x4_t gain_, makeup_;
  uint32x4_t driven_;
};
#endif

}  // namespace twill
