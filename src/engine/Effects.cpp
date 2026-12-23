#include "engine/Effects.h"
#ifdef TWILL_VITA_NEON
#include "engine/Neon.h"
#endif
#include "engine/VoiceDsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

#include "engine/SendReverb.h"

namespace twill {

namespace {
constexpr int kChorusFrames = 4096;  // 85 ms at 48 kHz
constexpr int kDelaySeconds = 8;     // a bar of 4/4 down to 30 BPM (longer ones are held to it)

#ifdef TWILL_VITA_NEON
float32x4_t gain_to_db(float32x4_t x) {
  constexpr float kLog[] = {-1.1514610310e-1f, 1.1676998740e-1f,  -1.2420140846e-1f, 1.4249322787e-1f,
                            -1.6668057665e-1f, 2.0000714765e-1f, -2.4999993993e-1f, 3.3333331174e-1f};
  const auto bits = vreinterpretq_s32_f32(x);
  const auto exponent = vshrq_n_s32(vsubq_s32(bits, vdupq_n_s32(0x3f3504f3)), 23);
  const auto z = vsubq_f32(vreinterpretq_f32_s32(vsubq_s32(bits, vshlq_n_s32(exponent, 23))), vdupq_n_f32(1));
  auto y = vdupq_n_f32(7.0376836292e-2f);
  for (const float term : kLog) y = vmlaq_f32(vdupq_n_f32(term), y, z);
  y = vmlaq_f32(vdupq_n_f32(-0.5f), y, z);
  const auto natural = vmlaq_f32(z, y, vmulq_f32(z, z));
  return vmlaq_n_f32(vmulq_n_f32(natural, 8.68588964f), vcvtq_f32_s32(exponent), 6.02059991f);
}

float32x4_t db_to_gain(float32x4_t db) {
  constexpr float kPower[] = {1.339887440e-3f, 9.618437358e-3f, 5.550332471e-2f,
                              2.402264791e-1f, 6.931472029e-1f, 1.0f};
  const auto octaves = vmulq_n_f32(db, 0.166096405f);
  const auto whole = vsubq_s32(vcvtq_s32_f32(vaddq_f32(octaves, vdupq_n_f32(128.5f))), vdupq_n_s32(128));
  const auto x = vsubq_f32(octaves, vcvtq_f32_s32(whole));
  auto y = vdupq_n_f32(1.535336188e-4f);
  for (const float term : kPower) y = vmlaq_f32(vdupq_n_f32(term), y, x);
  return vreinterpretq_f32_s32(vaddq_s32(vreinterpretq_s32_f32(y), vshlq_n_s32(whole, 23)));
}
#else
float gain_to_db(float x) { return 20 * std::log10(x); }
float db_to_gain(float db) { return std::pow(10.0f, db / 20); }
#endif

void shelf_or_peak(float* b, float* a, int kind, float freq, float gain_db, float rate) {
  // RBJ cookbook: kind 0 low shelf, 1 peak (Q 0.7), 2 high shelf.
  const float A = std::pow(10.0f, gain_db / 40);
  const float w = 2 * 3.14159265f * freq / rate;
  const float cw = std::cos(w), sw = std::sin(w);
  float b0, b1, b2, a0, a1, a2;
  if (kind == 1) {
    const float alpha = sw / (2 * 0.7f);
    b0 = 1 + alpha * A, b1 = -2 * cw, b2 = 1 - alpha * A;
    a0 = 1 + alpha / A, a1 = -2 * cw, a2 = 1 - alpha / A;
  } else {
    const float alpha = sw / 2 * std::sqrt(2.0f);  // shelf slope 1
    const float sA = 2 * std::sqrt(A) * alpha;
    if (kind == 0) {
      b0 = A * ((A + 1) - (A - 1) * cw + sA), b1 = 2 * A * ((A - 1) - (A + 1) * cw), b2 = A * ((A + 1) - (A - 1) * cw - sA);
      a0 = (A + 1) + (A - 1) * cw + sA, a1 = -2 * ((A - 1) + (A + 1) * cw), a2 = (A + 1) + (A - 1) * cw - sA;
    } else {
      b0 = A * ((A + 1) + (A - 1) * cw + sA), b1 = -2 * A * ((A - 1) + (A + 1) * cw), b2 = A * ((A + 1) + (A - 1) * cw - sA);
      a0 = (A + 1) - (A - 1) * cw + sA, a1 = 2 * ((A - 1) - (A + 1) * cw), a2 = (A + 1) - (A - 1) * cw - sA;
    }
  }
  b[0] = b0 / a0, b[1] = b1 / a0, b[2] = b2 / a0;
  a[0] = a1 / a0, a[1] = a2 / a0;
}
}  // namespace

namespace {
template <int Rate>
struct ReverbPair {
  ReverbT<clouds::FORMAT_32_BIT, Rate> clean;
  ReverbT<clouds::FORMAT_12_BIT, Rate> lofi;
};
}

struct Effects::Reverbs {
  ReverbPair<48000> at48;
  ReverbPair<32000> at32;
  ReverbPair<24000> at24;
  float clean_mem[16384];
  uint16_t lofi_mem[16384];
};

void Effects::ReverbsDeleter::operator()(Reverbs* r) const {
  r->~Reverbs();
  ::operator delete(r);
}

namespace {
template <class R, class T>
void init_reverb(R& r, T* mem) {
  r.Init(mem);
  r.set_diffusion(0.625f);
  r.set_input_gain(0.2f);
  r.set_amount(1.0f);  // fully wet: it's a send
}
}  // namespace

template <int Hz>
Effects::Rate Effects::make_rate() {
  constexpr float hz = Hz;
  const auto scaled = [](float at48) { return Hz == 48000 ? at48 : 1 - std::pow(1 - at48, 48000 / hz); };
  const float ms10 = std::exp(-1.0f / (0.010f * hz));
  const float ms100 = 1 - std::exp(-1.0f / (0.1f * hz));
  const float ms5 = 1 - std::exp(-1.0f / (0.005f * hz));
  return {hz, ms10, ms100, ms5, scaled(0.0005f), scaled(0.35f), Hz * kDelaySeconds};
}

Effects::Rate Effects::rate_for(int sample_rate) {
  if (sample_rate == 24000) return make_rate<24000>();
  if (sample_rate == 32000) return make_rate<32000>();
  return make_rate<48000>();
}

template <typename Fn>
void Effects::with_reverb(Fn&& fn) {
  const auto pick = [&](auto& pair) {
    if (reverb_lofi_) fn(pair.lofi, reverbs_->lofi_mem);
    else fn(pair.clean, reverbs_->clean_mem);
  };
  if (rate_.hz == 48000) pick(reverbs_->at48);
  else if (rate_.hz == 32000) pick(reverbs_->at32);
  else pick(reverbs_->at24);
}

Effects::Effects(int sample_rate)
    : rate_(rate_for(sample_rate)),
      chorus_buf_(size_t(kChorusFrames) * 2, 0.0f),
      delay_buf_(size_t(rate_.delay_frames) * 3, 0.0f),
      reverb_frames_(256 * 2, 0.0f) {
  void* mem = ::operator new(sizeof(Reverbs));
  std::memset(mem, 0, sizeof(Reverbs));
  reverbs_.reset(new (mem) Reverbs);
  with_reverb([](auto& r, auto* mem) { init_reverb(r, mem); });
  std::fill(std::begin(lim_need_), std::end(lim_need_), 1.0f);
  std::fill(std::begin(lim_hold_), std::end(lim_hold_), 1.0f);
  chorus_quiet_ = kChorusFrames + 1;
  reverb_quiet_ = int(rate_.hz);
}

Effects::~Effects() = default;

void Effects::update_eq(const MixSettings& m) {
  const float g[3] = {m.eq_low, m.eq_mid, m.eq_high};
  const float freq[3] = {120, 1000, 6000};
  for (int i = 0; i < 3; ++i) {
    if (g[i] == eq_gains_[i]) continue;
    eq_gains_[i] = g[i];
    float b[3], a[2];
    shelf_or_peak(b, a, i, freq[i], g[i] * 12, rate_.hz);
    eq_[i].b0 = b[0], eq_[i].b1 = b[1], eq_[i].b2 = b[2], eq_[i].a1 = a[0], eq_[i].a2 = a[1];
  }
}

void Effects::master_eq(const MixSettings& m, float* io, int n) {
  if (m.eq_low == 0 && m.eq_mid == 0 && m.eq_high == 0) return;  // flat: leave the signal untouched
  update_eq(m);
#ifdef TWILL_VITA_NEON
  for (auto& b : eq_) {
    auto z1 = vld1_f32(b.z1);
    auto z2 = vld1_f32(b.z2);
    for (int i = 0; i < n; ++i) {
      auto x = vld1_f32(io + 2 * i);
      auto y = vmla_n_f32(z1, x, b.b0);
      z1 = vadd_f32(vmls_n_f32(vmul_n_f32(x, b.b1), y, b.a1), z2);
      z2 = vmls_n_f32(vmul_n_f32(x, b.b2), y, b.a2);
      vst1_f32(io + 2 * i, y);
    }
    vst1_f32(b.z1, z1);
    vst1_f32(b.z2, z2);
  }
#else
  for (int i = 0; i < n; ++i)
    for (int ch = 0; ch < 2; ++ch) {
      float x = io[2 * i + ch];
      for (Biquad& b : eq_) x = b.process(x, ch);
      io[2 * i + ch] = x;
    }
#endif
}

Effects::CompressorCurve Effects::compressor_curve(const MixSettings& m) const {
  CompressorCurve c;
  c.set_threshold = m.comp_threshold, c.set_ratio = m.comp_ratio, c.set_release = m.comp_release;
  c.threshold = comp_threshold_db(m.comp_threshold);
  c.slope = 1 - 1 / comp_ratio(m.comp_ratio);
  // Makeup: half the reduction a full-scale signal would get, so it doesn't just get quieter.
  c.makeup = comp_makeup_db(m.comp_threshold, m.comp_ratio);
  c.release = std::exp(-1.0f / (comp_release_seconds(m.comp_release) * rate_.hz));
  // Below the threshold there's no reduction: the gain is the makeup alone, with no logs to take.
  c.below_env = std::pow(10.0f, c.threshold / 20) - 1e-9f;
  c.makeup_gain = std::pow(10.0f, c.makeup / 20);
  return c;
}

void Effects::master_compressor(const MixSettings& m, float* io, int n) {
  if (m.comp_threshold <= 0) {  // off: untouched
    comp_gr_db_ = 0;
    return;
  }
  if (m.comp_threshold != comp_.set_threshold || m.comp_ratio != comp_.set_ratio || m.comp_release != comp_.set_release)
    comp_ = compressor_curve(m);
  // A peak envelope (instant up, falling at the release rate) sets the target reduction; the
  // reduction then rises towards it over the attack time and follows the envelope down.
  const float attack = rate_.comp_attack;
  float gr = comp_gr_db_, env = comp_env_;
#ifdef TWILL_VITA_NEON
  for (int at = 0; at < n; at += 4) {
    const int count = std::min(4, n - at);
    float levels[4] = {};
    for (int i = 0; i < count; ++i) {
      const float* frame = io + 2 * (at + i);
      env = std::max(std::max(std::fabs(frame[0]), std::fabs(frame[1])), env * comp_.release);
      levels[i] = env;
    }
    float gains[4] = {comp_.makeup_gain, comp_.makeup_gain, comp_.makeup_gain, comp_.makeup_gain};
    if (gr != 0 || *std::max_element(levels, levels + 4) > comp_.below_env) {
      const auto over = vsubq_f32(gain_to_db(vaddq_f32(vld1q_f32(levels), vdupq_n_f32(1e-9f))),
                                  vdupq_n_f32(comp_.threshold));
      float targets[4], reductions[4] = {};
      vst1q_f32(targets, vmulq_n_f32(vmaxq_f32(over, vdupq_n_f32(0)), comp_.slope));
      for (int i = 0; i < count; ++i) {
        gr = targets[i] > gr ? targets[i] + (gr - targets[i]) * attack : targets[i];
        reductions[i] = gr;
      }
      vst1q_f32(gains, db_to_gain(vsubq_f32(vdupq_n_f32(comp_.makeup), vld1q_f32(reductions))));
    }
    for (int i = 0; i < count; ++i)
      vst1_f32(io + 2 * (at + i), vmul_n_f32(vld1_f32(io + 2 * (at + i)), gains[i]));
  }
#else
  for (int i = 0; i < n; ++i) {
    const float peak = std::max(std::fabs(io[2 * i]), std::fabs(io[2 * i + 1]));
    env = std::max(peak, env * comp_.release);
    float g = comp_.makeup_gain;
    if (env > comp_.below_env || gr != 0) {
      const float over = gain_to_db(env + 1e-9f) - comp_.threshold;
      const float target = over > 0 ? over * comp_.slope : 0;
      gr = target > gr ? target + (gr - target) * attack : target;
      g = db_to_gain(comp_.makeup - gr);
    }
    io[2 * i] *= g;
    io[2 * i + 1] *= g;
  }
#endif
  comp_gr_db_ = gr;
  comp_env_ = env;
}

void Effects::master_out(const MixSettings& m, float* io, int n, float boost) {
  constexpr int L = kLimiterDelay;
  const float release = rate_.limiter_release;
  const float level_glide = rate_.level_glide;
  const float target = m.master * boost;
  if (master_gain_ < 0) master_gain_ = target;
  if (unity_history_ && master_gain_ == 1 && target == 1 && m.limiter && n <= L) {
    int i = 0;
#ifdef TWILL_VITA_NEON
    auto peak = vdupq_n_f32(0);
    for (; i + 4 <= 2 * n; i += 4) peak = vmaxq_f32(peak, vabsq_f32(vld1q_f32(io + i)));
    if (neon::maximum(peak) > kCeiling) i = -1;
#endif
    while (i >= 0 && i < 2 * n && std::fabs(io[i]) <= kCeiling) ++i;
    if (i == 2 * n) {
      auto exchange = [&](int pos, int count) {
        float* delay = lim_audio_ + 2 * lim_pos_;
        float* samples = io + 2 * pos;
        int j = 0;
#ifdef TWILL_VITA_NEON
        for (; j + 4 <= 2 * count; j += 4) {
          auto next = vld1q_f32(samples + j);
          vst1q_f32(samples + j, vld1q_f32(delay + j));
          vst1q_f32(delay + j, next);
        }
#endif
        for (; j < 2 * count; ++j) std::swap(samples[j], delay[j]);
        lim_pos_ = (lim_pos_ + count) % L;
      };
      int first = std::min(n, L - lim_pos_);
      exchange(0, first);
      if (first < n) exchange(first, n - first);
      lim_need_pos_ = (lim_need_pos_ + n) % (L + 1);
      return;
    }
  }
  if (m.limiter && target == 1.0f && master_gain_ == 1.0f) {
    if (!lim_constant_ && lim_window_min_ == 1.0f) {
      const float next_release = lim_release_ + (1.0f - lim_release_) * release;
      if (next_release == lim_release_) {
        bool all = true;
        for (int k = 0; k <= L; ++k)
          if (k < L && lim_hold_[k] != lim_release_) { all = false; break; }
        if (all) {
          float sum = 0.0f;
          for (int k = 0; k < L; ++k) sum += lim_hold_[k];
          if (sum == lim_hold_sum_) lim_constant_ = true;
        }
      }
    }
    if (lim_constant_) {
      bool quiet = true;
      for (int i = 0; i < n; ++i) {
        const float peak = std::max(std::fabs(io[2 * i]), std::fabs(io[2 * i + 1]));
        if (peak > kCeiling) { quiet = false; break; }
      }
      if (quiet) {
        const float gain = lim_hold_sum_ / L;
        float* const audio = lim_audio_;
        int pos = lim_pos_;
        for (int i = 0; i < n; ++i) {
          const float l = io[2 * i], r = io[2 * i + 1];
          const float out_l = audio[2 * pos], out_r = audio[2 * pos + 1];
          audio[2 * pos] = l;
          audio[2 * pos + 1] = r;
          io[2 * i] = std::max(-1.0f, std::min(1.0f, out_l * gain));
          io[2 * i + 1] = std::max(-1.0f, std::min(1.0f, out_r * gain));
          if (++pos == L) pos = 0;
        }
        lim_pos_ = pos;
        lim_need_pos_ = (lim_need_pos_ + n) % (L + 1);
        return;
      }
      lim_constant_ = false;
    }
  } else {
    lim_constant_ = false;
  }
  float gain_state = master_gain_;
  bool unity = unity_history_;
  float release_state = lim_release_;
  float hold_sum = lim_hold_sum_;
  float window_min = lim_window_min_;
  int pos = lim_pos_;
  int need_pos = lim_need_pos_;
  float* const need = lim_need_;
  float* const hold = lim_hold_;
  float* const audio = lim_audio_;
  for (int i = 0; i < n; ++i) {
    gain_state += (target - gain_state) * level_glide;
    const float l = io[2 * i] * gain_state, r = io[2 * i + 1] * gain_state;
    const float peak = std::max(std::fabs(l), std::fabs(r));
    const float expired = need[need_pos];
    const float added = peak > kCeiling ? kCeiling / peak : 1.0f;
    if (added < 1) {
      unity = false;
      lim_constant_ = false;
    }
    need[need_pos] = added;
    if (++need_pos == L + 1) need_pos = 0;
    if (added <= window_min) {
      window_min = added;
    } else if (expired == window_min) {
      float m = need[0];
      for (int k = 1; k <= L; ++k)
        if (need[k] < m) m = need[k];
      window_min = m;
    }
    const float need_gain = window_min;
    release_state = need_gain < release_state ? need_gain : release_state + (need_gain - release_state) * release;
    hold_sum += release_state - hold[pos];
    hold[pos] = release_state;
    const float gain = hold_sum / L;
    const float out_l = audio[2 * pos], out_r = audio[2 * pos + 1];
    audio[2 * pos] = l;
    audio[2 * pos + 1] = r;
    if (m.limiter) {
      io[2 * i] = std::max(-1.0f, std::min(1.0f, out_l * gain));
      io[2 * i + 1] = std::max(-1.0f, std::min(1.0f, out_r * gain));
    } else {
      io[2 * i] = fast_tanh(out_l);
      io[2 * i + 1] = fast_tanh(out_r);
    }
    if (++pos == L) {
      pos = 0;
      hold_sum = 0;
      for (int k = 0; k < L; ++k) hold_sum += hold[k];
    }
  }
  master_gain_ = gain_state;
  unity_history_ = unity;
  lim_release_ = release_state;
  lim_hold_sum_ = hold_sum;
  lim_window_min_ = window_min;
  lim_pos_ = pos;
  lim_need_pos_ = need_pos;
}

namespace {
bool silent(const float* x, int n) {
  int i = 0;
#ifdef TWILL_VITA_NEON
  for (; i + 4 <= 2 * n; i += 4) {
    auto zero = vreinterpretq_u64_u32(vceqq_f32(vld1q_f32(x + i), vdupq_n_f32(0)));
    if ((zero[0] & zero[1]) != UINT64_MAX) return false;
  }
#endif
  for (; i < 2 * n; ++i)
    if (x[i] != 0) return false;
  return true;
}
}  // namespace

bool Effects::advance_dry(const MixSettings& m, float tempo, float bar_beats, int frames, int grids) {
  if (m.eq_low != 0 || m.eq_mid != 0 || m.eq_high != 0 || m.comp_threshold > 0 ||
      chorus_quiet_ <= kChorusFrames || !reverb_asleep() || reverb_lofi_ != m.reverb_lofi ||
      (!delay_pristine_ && !delay_asleep_)) return false;
  const int kDelayFrames = rate_.delay_frames;
  const float beats = delay_division_beats(delay_division(m.delay_time), bar_beats);
  const float target = std::min(float(kDelayFrames - 2), beats * 60.0f / std::max(20.0f, tempo) * rate_.hz);
  if (delay_time_ <= 0) delay_time_ = target;
  if (target != delay_time_) return false;
  comp_gr_db_ = 0;
  const float step = (0.1f + m.chorus_rate * 2.9f) / rate_.hz * float(frames);
  for (int i = 0; i < grids; ++i) {
    chorus_phase_ += step;
    if (chorus_phase_ >= 1.0f) chorus_phase_ -= 1.0f;
  }
  skip_delay(frames * grids);
  chorus_quiet_ = std::min(chorus_quiet_ + frames * grids, 1 << 30);
  chorus_pos_ = (chorus_pos_ + frames * grids) % kChorusFrames;
  return true;
}

void Effects::process(const MixSettings& m, float tempo, const float* chorus_in, const float* delay_in,
                      const float* reverb_in, float* out, int n, float bar_beats) {
  add_chorus(m, chorus_in, out, n);
  add_delay(m, tempo, delay_in, out, n, bar_beats);
  add_reverb(m, reverb_in, out, n);
}

int Effects::sounding(const float* chorus_in, const float* delay_in, const float* reverb_in, int n) const {
  return int(chorus_quiet_ <= kChorusFrames || !silent(chorus_in, n)) +
         int((!delay_pristine_ && !delay_asleep_) || !silent(delay_in, n)) +
         int(!reverb_asleep() || !silent(reverb_in, n));
}

void Effects::add_returns(const float* chorus, const float* delay, const float* reverb, float* out, int n) {
  int i = 0;
  if (chorus) {
#ifdef TWILL_VITA_NEON
    for (; i + 4 <= 2 * n; i += 4) vst1q_f32(out + i, vaddq_f32(vld1q_f32(out + i), vld1q_f32(chorus + i)));
    for (; i < 2 * n; i += 2) vst1_f32(out + i, vadd_f32(vld1_f32(out + i), vld1_f32(chorus + i)));
#else
    for (; i < 2 * n; ++i) out[i] += chorus[i];
#endif
  }
  if (delay)
    for (i = 0; i < 2 * n; ++i) out[i] += delay[i];
  if (reverb) {
    i = 0;
#ifdef TWILL_VITA_NEON
    for (; i + 4 <= 2 * n; i += 4) vst1q_f32(out + i, vaddq_f32(vld1q_f32(out + i), vld1q_f32(reverb + i)));
#endif
    for (; i < 2 * n; ++i) out[i] += reverb[i];
  }
}

bool Effects::add_chorus(const MixSettings& m, const float* chorus_in, float* out, int n) {
  // Chorus: two taps per side, swept in opposite directions (a quarter of a cycle apart, so the
  // four sweeps are the sine and cosine of one phase and their negatives, turned sample by sample).
  {
    const float rate_hz = 0.1f + m.chorus_rate * 2.9f;
    const float depth = 2 + m.chorus_depth * 10;  // ms
    const float step = rate_hz / rate_.hz;
    const float frames_per_ms = rate_.hz / 1000;
    chorus_quiet_ = silent(chorus_in, n) ? std::min(chorus_quiet_ + n, 1 << 30) : 0;
    if (chorus_quiet_ > kChorusFrames + n) {
      // Asleep: the ring holds only silence. Keep time moving, so waking up sounds the same.
      chorus_phase_ += step * float(n);
      if (chorus_phase_ >= 1.0f) chorus_phase_ -= 1.0f;
      chorus_pos_ = (chorus_pos_ + n) % kChorusFrames;
      return false;
    } else {
      float s = std::sin(6.2831853f * chorus_phase_), c = std::cos(6.2831853f * chorus_phase_);
      const float rs = std::sin(6.2831853f * step), rc = std::cos(6.2831853f * step);
      for (int i = 0; i < n; ++i) {
        chorus_buf_[size_t(2 * chorus_pos_)] = chorus_in[2 * i];
        chorus_buf_[size_t(2 * chorus_pos_ + 1)] = chorus_in[2 * i + 1];
        chorus_phase_ += step;
        if (chorus_phase_ >= 1) chorus_phase_ -= 1;
        const float s1 = s * rc + c * rs;
        c = c * rc - s * rs;
        s = s1;
#ifdef TWILL_VITA_NEON
        const float32x4_t sweep = {s, c, -s, -c};
        auto one = vdupq_n_f32(1);
        auto ms = vmlaq_n_f32(vdupq_n_f32(12), vaddq_f32(one, sweep), depth * 0.5f);
        auto pos = vmlsq_n_f32(vdupq_n_f32(float(chorus_pos_)), ms, frames_per_ms);
        auto wrap = vcltq_f32(pos, vdupq_n_f32(0));
        pos = vaddq_f32(pos, vbslq_f32(wrap, vdupq_n_f32(kChorusFrames), vdupq_n_f32(0)));
        auto indices = vcvtq_s32_f32(pos);
        auto f = vsubq_f32(pos, vcvtq_f32_s32(indices));
        float32x4_t a, b;
        for (int k = 0; k < 4; ++k) {
          int index = indices[k] == kChorusFrames ? 0 : indices[k];
          a[k] = chorus_buf_[2 * index + k / 2];
          if (++index == kChorusFrames) index = 0;
          b[k] = chorus_buf_[2 * index + k / 2];
        }
        auto taps = vmlaq_f32(vmulq_f32(a, vsubq_f32(one, f)), b, f);
        auto wet = vpadd_f32(vget_low_f32(taps), vget_high_f32(taps));
        vst1_f32(out + 2 * i, vmla_n_f32(vld1_f32(out + 2 * i), wet, 0.5f));
#else
        const float sweep[4] = {s, c, -s, -c};  // sin(2 pi (phase + k / 4))
        for (int ch = 0; ch < 2; ++ch) {
          float wet = 0;
          for (int tap = 0; tap < 2; ++tap) {
            const float d_ms = 12 + depth * 0.5f * (1 + sweep[ch * 2 + tap]);
            float rp = float(chorus_pos_) - d_ms * frames_per_ms;
            if (rp < 0) rp += kChorusFrames;
            int i0 = int(rp);
            const float f = rp - float(i0);
            if (i0 >= kChorusFrames) i0 -= kChorusFrames;  // rounded up to the ring's end (see the delay)
            const int i1 = i0 + 1 == kChorusFrames ? 0 : i0 + 1;
            wet += chorus_buf_[size_t(2 * i0 + ch)] * (1 - f) + chorus_buf_[size_t(2 * i1 + ch)] * f;
          }
          out[2 * i + ch] += wet * 0.5f;
        }
#endif
        if (++chorus_pos_ == kChorusFrames) chorus_pos_ = 0;
      }
    }
  }
  return true;
}

void Effects::skip_delay(int frames) {
  const bool clear = !delay_pristine_ && delay_quiet_ <= rate_.delay_frames;
  delay_quiet_ = std::min(delay_quiet_ + frames, 1 << 30);
  while (frames > 0) {
    const int run = std::min(frames, rate_.delay_frames - delay_pos_);
    if (clear) std::fill_n(delay_buf_.data() + 3 * delay_pos_, 3 * run, 0.0f);
    delay_pos_ += run;
    if (delay_pos_ == rate_.delay_frames) delay_pos_ = 0;
    frames -= run;
  }
}

bool Effects::add_delay(const MixSettings& m, float tempo, const float* delay_in, float* out, int n, float bar_beats) {
  // Delay: the time a division of the beat, smoothed so changes glide. The first echo is in the
  // centre; from the second they ping-pong, left then right, as far apart as the width says (0: all
  // in the centre, 1: hard left and right), each panned at constant power.
  {
    const int kDelayFrames = rate_.delay_frames;
    const float glide = rate_.delay_glide, damping = rate_.delay_damping;
    const float beats = delay_division_beats(delay_division(m.delay_time), bar_beats);
    const float target = std::min(float(kDelayFrames - 2), beats * 60.0f / std::max(20.0f, tempo) * rate_.hz);
    if (delay_time_ <= 0) delay_time_ = target;
    const float fb = m.delay_feedback * 0.9f;
    const bool in_silent = silent(delay_in, n);
    if (!in_silent) delay_pristine_ = false;
    const int quiet_needed = delay_pristine_ ? kDelayFrames : int(std::max(delay_time_, target)) + n + 2;
    if (delay_pristine_ && delay_time_ == target && delay_quiet_ <= kDelayFrames) {
      skip_delay(n);
      return false;
    } else if (in_silent && delay_quiet_ > std::min(quiet_needed, kDelayFrames)) {
      if (!delay_asleep_) {
        delay_lp_[0] = delay_lp_[1] = delay_lp_[2] = 0;
        delay_asleep_ = true;
      }
      if (target != delay_time_) delay_time_ += (target - delay_time_) * (1 - std::pow(1 - glide, float(n)));
      skip_delay(n);
      return false;
    } else {
      delay_asleep_ = false;
      float loudest = 0;
      const float theta = (1 - std::max(0.0f, std::min(1.0f, m.delay_width))) * 0.78539816f;
      const float ct = std::cos(theta), st = std::sin(theta);
      const float mid = 0.5f * (ct + st), side = 0.5f * (ct - st);  // an echo on the left: ct left, st right
      constexpr float kCentre = 0.70710678f;
      for (int i = 0; i < n; ++i) {
        delay_time_ += (target - delay_time_) * glide;
        // In double: as a float, a position just short of the ring's end can round up to the end
        // itself, and the read then goes past the ring.
        double rp = double(delay_pos_) - double(delay_time_);
        if (rp < 0) rp += kDelayFrames;
        int i0 = int(rp);
        const float f = float(rp - double(i0));
        if (i0 >= kDelayFrames) i0 -= kDelayFrames;
        const int i1 = i0 + 1 == kDelayFrames ? 0 : i0 + 1;
#ifdef TWILL_VITA_NEON
        auto load = [](const float* p) { return vcombine_f32(vld1_f32(p), vdup_n_f32(p[2])); };
        auto a = load(delay_buf_.data() + 3 * i0);
        auto b = load(delay_buf_.data() + 3 * i1);
        auto tap = vmlaq_n_f32(vmulq_n_f32(a, 1 - f), b, f);
        auto last = load(delay_lp_);
        auto lp = vmlaq_n_f32(last, vsubq_f32(tap, last), damping);
        vst1_f32(delay_lp_, vget_low_f32(lp));
        delay_lp_[2] = lp[2];
#else
        float tap[3];  // centre, left, right
        for (int ch = 0; ch < 3; ++ch) tap[ch] = delay_buf_[size_t(3 * i0 + ch)] * (1 - f) + delay_buf_[size_t(3 * i1 + ch)] * f;
        for (int ch = 0; ch < 3; ++ch) delay_lp_[ch] += (tap[ch] - delay_lp_[ch]) * damping;
#endif
        // The input (mono sum) makes the first echo; that feeds the left, and each side the other.
        const float wc = 0.5f * (delay_in[2 * i] + delay_in[2 * i + 1]);
        const float wl = (delay_lp_[0] + delay_lp_[2]) * fb, wr = delay_lp_[1] * fb;
        delay_buf_[size_t(3 * delay_pos_)] = wc;
        delay_buf_[size_t(3 * delay_pos_ + 1)] = wl;
        delay_buf_[size_t(3 * delay_pos_ + 2)] = wr;
        loudest = std::max(loudest, std::max(std::fabs(wc), std::max(std::fabs(wl), std::fabs(wr))));
        const float sum = tap[1] + tap[2], diff = tap[1] - tap[2];
        out[2 * i] += tap[0] * kCentre + mid * sum + side * diff;
        out[2 * i + 1] += tap[0] * kCentre + mid * sum - side * diff;
        if (++delay_pos_ == kDelayFrames) delay_pos_ = 0;
      }
      delay_quiet_ = loudest < inaudible_return_ ? std::min(delay_quiet_ + n, 1 << 30) : 0;
    }
  }
  return true;
}

bool Effects::add_reverb(const MixSettings& m, const float* reverb_in, float* out, int n) {
  {
    if (m.reverb_lofi != reverb_lofi_) {  // the other one starts empty, not with an old tail
      reverb_lofi_ = m.reverb_lofi;
      with_reverb([](auto& r, auto* mem) { init_reverb(r, mem); });
    }
    if (!silent(reverb_in, n)) reverb_quiet_ = 0;
    if (!reverb_asleep()) {
      clouds::FloatFrame* frames = reinterpret_cast<clouds::FloatFrame*>(reverb_frames_.data());
      for (int i = 0; i < n; ++i) frames[i] = clouds::FloatFrame{reverb_in[2 * i], reverb_in[2 * i + 1]};
      with_reverb([&](auto& r, auto*) {
        r.set_time(0.5f + m.reverb_size * 0.48f);
        r.set_lp(0.3f + m.reverb_tone * 0.6f);
        r.Process(frames, size_t(n));
      });
      float loudest = 0;
      int i = 0;
#ifdef TWILL_VITA_NEON
      auto peak = vdupq_n_f32(0);
      for (; i + 2 <= n; i += 2) {
        float32x4_t wet;
        std::memcpy(&wet, frames + i, sizeof wet);
        peak = vmaxq_f32(peak, vabsq_f32(wet));
        vst1q_f32(out + 2 * i, vaddq_f32(vld1q_f32(out + 2 * i), wet));
      }
      loudest = neon::maximum(peak);
#endif
      for (; i < n; ++i) {
        out[2 * i] += frames[i].l;
        out[2 * i + 1] += frames[i].r;
        loudest = std::max(loudest, std::max(std::fabs(frames[i].l), std::fabs(frames[i].r)));
      }
      if (loudest < inaudible_return_) reverb_quiet_ += n;
      else reverb_quiet_ = 0;
      return true;
    }
  }
  return false;
}

}  // namespace twill
