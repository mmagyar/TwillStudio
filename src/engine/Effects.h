// The send effects and the master section (design §6, "Mixer and effects"): chorus, a tempo-synced
// ping-pong delay and a reverb (Clouds' reverb, in engine/SendReverb.h: clean, or Lo-fi as the original)
// on send buses, then a three-band EQ.
// Real-time safe: all memory is allocated up front.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "model/Project.h"
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

namespace twill {

class Effects {
 public:
  explicit Effects(int sample_rate = 48000);
  ~Effects();

  // In: the three send buses (interleaved stereo, n frames). Out: added to `out`.
  // `bar_beats`: a bar's length in beats, for the delay's longest time.
  void process(const MixSettings& m, float tempo, const float* chorus_in, const float* delay_in,
               const float* reverb_in, float* out, int n, float bar_beats = 4);
  bool add_chorus(const MixSettings& m, const float* chorus_in, float* out, int n);
  bool add_delay(const MixSettings& m, float tempo, const float* delay_in, float* out, int n, float bar_beats);
  bool add_reverb(const MixSettings& m, const float* reverb_in, float* out, int n);
  int sounding(const float* chorus_in, const float* delay_in, const float* reverb_in, int n) const;
  static void add_returns(const float* chorus, const float* delay, const float* reverb, float* out, int n);
  // The master EQ, in place.
  void master_eq(const MixSettings& m, float* io, int n);
  bool advance_dry(const MixSettings& m, float tempo, float bar_beats, int frames, int grids);
#ifdef TWILL_VITA_NEON
  template <int Frames, typename Mixer>
  void dry_out(const MixSettings& m, const Mixer& mix, float* out, float boost, float32x4_t& high) {
    static_assert(Frames % 4 == 0);
    const bool seamless = (unity_history_ || lim_constant_) && master_gain_ == 1 && m.master * boost == 1 &&
                          m.limiter && mix.peak() <= kCeiling;
    if (seamless) {
      const float gain = lim_constant_ ? lim_hold_sum_ / kLimiterDelay : 1.0f;
      int pos = lim_pos_;
      int remaining = Frames;
      int offset = 0;
      while (remaining > 0) {
        const int count = std::min(remaining, kLimiterDelay - pos);
        float* const ring = lim_audio_ + 2 * pos;
        float* const dst = out + 2 * offset;
        if (gain == 1.0f) {
          for (int i = 0; i < count; i += 4) {
            auto d0 = vld1q_f32(ring + 2 * i);
            auto d1 = vld1q_f32(ring + 2 * i + 4);
            mix.write_segment(ring + 2 * i, offset + i, 4);
            vst1q_f32(dst + 2 * i, d0);
            vst1q_f32(dst + 2 * i + 4, d1);
            high = vmaxq_f32(high, vabsq_f32(d0));
            high = vmaxq_f32(high, vabsq_f32(d1));
          }
        } else {
          const auto lo = vdupq_n_f32(-1.0f);
          const auto hi = vdupq_n_f32(1.0f);
          for (int i = 0; i < count; i += 4) {
            auto d0 = vmaxq_f32(lo, vminq_f32(hi, vmulq_n_f32(vld1q_f32(ring + 2 * i), gain)));
            auto d1 = vmaxq_f32(lo, vminq_f32(hi, vmulq_n_f32(vld1q_f32(ring + 2 * i + 4), gain)));
            mix.write_segment(ring + 2 * i, offset + i, 4);
            vst1q_f32(dst + 2 * i, d0);
            vst1q_f32(dst + 2 * i + 4, d1);
            high = vmaxq_f32(high, vabsq_f32(d0));
            high = vmaxq_f32(high, vabsq_f32(d1));
          }
        }
        offset += count;
        remaining -= count;
        pos += count;
        if (pos == kLimiterDelay) pos = 0;
      }
      lim_pos_ = pos;
      int np = lim_need_pos_ + Frames;
      if (np >= kLimiterDelay + 1) np -= kLimiterDelay + 1;
      lim_need_pos_ = np;
    } else {
      mix.write(out, Frames);
      master_out(m, out, Frames, boost);
      for (int i = 0; i < 2 * Frames; i += 4)
        high = vmaxq_f32(high, vabsq_f32(vld1q_f32(out + i)));
    }
  }
#endif
  // The master compressor, in place: stereo-linked, 10 ms attack, automatic makeup gain.
  void master_compressor(const MixSettings& m, float* io, int n);
  float gain_reduction_db() const { return comp_gr_db_; }  // the latest, for a meter
  // The last stage, in place: the master level (smoothed, so automating it doesn't click), then a
  // look-ahead peak limiter with its ceiling at -0.3 dBFS, or with the limiter off, a tanh soft
  // clip. Either way the audio is delayed by kLimiterDelay frames, so switching doesn't jump.
  // `boost` multiplies the master level, before the limiter (the device's output boost).
  void set_excess_gain(float gain) { inaudible_return_ = kInaudibleReturn / gain; }
  static constexpr int kLimiterDelay = 64;  // 1.3 ms at 48 kHz, 2.7 ms at 24 kHz
  static constexpr float kCeiling = 0.966f;
  void master_out(const MixSettings& m, float* io, int n, float boost = 1);
#ifdef TWILL_VITA_NEON
  bool dry_fast_span(const MixSettings& m, const float* source, const float* peaks, int grids, int frames,
                     float* out, float boost, float32x4_t& high) {
    for (int j = 0; j < grids; ++j)
      if (peaks[j] > kCeiling) return false;
    if (!((unity_history_ || lim_constant_) && master_gain_ == 1 && m.master * boost == 1 && m.limiter))
      return false;
    const int total = grids * frames;
    const float gain = lim_constant_ ? lim_hold_sum_ / kLimiterDelay : 1.0f;
    int pos = lim_pos_;
    int offset = 0;
    int remaining = total;
    while (remaining > 0) {
      const int count = std::min(remaining, kLimiterDelay - pos);
      float* const ring = lim_audio_ + 2 * pos;
      float* const dst = out + 2 * offset;
      if (gain == 1.0f) {
        for (int i = 0; i < count; i += 4) {
          auto d0 = vld1q_f32(ring + 2 * i);
          auto d1 = vld1q_f32(ring + 2 * i + 4);
          const float* src = source + 2 * (offset + i);
          vst1q_f32(ring + 2 * i, vld1q_f32(src));
          vst1q_f32(ring + 2 * i + 4, vld1q_f32(src + 4));
          vst1q_f32(dst + 2 * i, d0);
          vst1q_f32(dst + 2 * i + 4, d1);
          high = vmaxq_f32(high, vabsq_f32(d0));
          high = vmaxq_f32(high, vabsq_f32(d1));
        }
      } else {
        const auto lo = vdupq_n_f32(-1.0f);
        const auto hi = vdupq_n_f32(1.0f);
        for (int i = 0; i < count; i += 4) {
          auto d0 = vmaxq_f32(lo, vminq_f32(hi, vmulq_n_f32(vld1q_f32(ring + 2 * i), gain)));
          auto d1 = vmaxq_f32(lo, vminq_f32(hi, vmulq_n_f32(vld1q_f32(ring + 2 * i + 4), gain)));
          const float* src = source + 2 * (offset + i);
          vst1q_f32(ring + 2 * i, vld1q_f32(src));
          vst1q_f32(ring + 2 * i + 4, vld1q_f32(src + 4));
          vst1q_f32(dst + 2 * i, d0);
          vst1q_f32(dst + 2 * i + 4, d1);
          high = vmaxq_f32(high, vabsq_f32(d0));
          high = vmaxq_f32(high, vabsq_f32(d1));
        }
      }
      offset += count;
      remaining -= count;
      pos += count;
      if (pos == kLimiterDelay) pos = 0;
    }
    lim_pos_ = pos;
    lim_need_pos_ = (lim_need_pos_ + total) % (kLimiterDelay + 1);
    return true;
  }
#endif

 private:
  struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] = {}, z2[2] = {};
    float process(float x, int ch) {
      const float y = b0 * x + z1[ch];
      z1[ch] = b1 * x - a1 * y + z2[ch];
      z2[ch] = b2 * x - a2 * y;
      return y;
    }
  };
  struct Rate {
    float hz;
    float comp_attack, limiter_release, level_glide;
    float delay_glide, delay_damping;
    int delay_frames;
  };
  template <int Hz>
  static Rate make_rate();
  static Rate rate_for(int sample_rate);
  template <typename Fn>
  void with_reverb(Fn&& fn);
  void update_eq(const MixSettings& m);
  void skip_delay(int frames);
  bool reverb_asleep() const { return reverb_quiet_ >= int(rate_.hz * 0.5f); }
  const Rate rate_;
  static constexpr float kInaudibleReturn = 3.1623e-5f;
  float inaudible_return_ = kInaudibleReturn;
  struct CompressorCurve {
    float set_threshold = -1, set_ratio = -1, set_release = -1;
    float threshold = 0, slope = 0, makeup = 0, release = 0, below_env = 0, makeup_gain = 1;
  };
  CompressorCurve compressor_curve(const MixSettings& m) const;
  CompressorCurve comp_;
  float comp_gr_db_ = 0;  // current gain reduction, dB (positive)
  // Master level and limiter.
  float master_gain_ = -1;                 // smoothed; -1 until the first block
  float lim_audio_[2 * kLimiterDelay] = {};  // stereo delay line
  float lim_need_[kLimiterDelay + 1] = {};   // the gain each recent input frame needs
  float lim_hold_[kLimiterDelay] = {};       // the held-and-released gain, for the averaging
  float lim_window_min_ = 1;
  float lim_hold_sum_ = kLimiterDelay;
  bool unity_history_ = true;
  bool lim_constant_ = false;
  float lim_release_ = 1;                  // the gain before averaging
  int lim_pos_ = 0, lim_need_pos_ = 0;
  float comp_env_ = 0;    // the peak envelope it follows

  // Each effect sleeps once nothing has been sent to it for long enough that it has nothing left to
  // play (its ring all silence), and wakes with the next block sent to it.
  // Chorus.
  alignas(64) std::vector<float> chorus_buf_;  // stereo ring
  int chorus_pos_ = 0;
  float chorus_phase_ = 0;
  int chorus_quiet_ = 0;           // frames since anything was sent to it
  // Delay.
  alignas(64) std::vector<float> delay_buf_;   // ring of three channels: the first echo (centre), left, right
  int delay_pos_ = 0;
  float delay_lp_[3] = {};
  float delay_time_ = 0;           // smoothed, in samples
  int delay_quiet_ = 0;            // frames since it last wrote anything above -90 dB
  bool delay_asleep_ = false;
  bool delay_pristine_ = true;
  alignas(64) int reverb_quiet_ = 0;           // frames since it last had input or played above -90 dB
  // The reverb, clean and Lo-fi (MixSettings::reverb_lofi), each built in zeroed memory: it reads
  // some of its state before setting it. Switching clears the one switched to.
  struct Reverbs;
  struct ReverbsDeleter {
    void operator()(Reverbs* r) const;
  };
  std::unique_ptr<Reverbs, ReverbsDeleter> reverbs_;
  bool reverb_lofi_ = false;
  std::vector<float> reverb_frames_;
  // EQ.
  alignas(64) Biquad eq_[3];
  float eq_gains_[3] = {99, 99, 99};
};

}  // namespace twill
