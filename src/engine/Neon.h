#pragma once

#include <algorithm>
#include <arm_neon.h>
#include <cmath>
#include <cstring>

#include "perf/Counters.h"

namespace twill::neon {
struct Four {
  float32x4_t v;
  Four() = default;
  Four(float32x4_t x) : v(x) {}
  Four(float x) : v{x, x, x, x} {}
  Four(float a, float b, float c, float d) : v{a, b, c, d} {}
  float operator[](int i) const { return v[i]; }
  friend Four operator+(Four a, Four b) { return vaddq_f32(a.v, b.v); }
  friend Four operator-(Four a, Four b) { return vsubq_f32(a.v, b.v); }
  friend Four operator*(Four a, Four b) { return vmulq_f32(a.v, b.v); }
  Four trunc() const { return vcvtq_f32_s32(vcvtq_s32_f32(v)); }
};

template <bool Packed = false>
inline Four cubic(int16x4_t a, int16x4_t b, int16x4_t c, int16x4_t d, Four f) {
  int16x4_t m = a, x = b, y = c, z = d;
  asm volatile(
      "vtrn.16 %P0, %P1\n\t"
      "vtrn.16 %P2, %P3\n\t"
      "vtrn.32 %P0, %P2\n\t"
      "vtrn.32 %P1, %P3"
      : "+w"(m), "+w"(x), "+w"(y), "+w"(z));
  if constexpr (Packed) {
    auto slope = vsub_s16(y, m), v = vshl_n_s16(vsub_s16(x, y), 1);
    auto w = vadd_s16(slope, v), t = vadd_s16(vadd_s16(w, v), vsub_s16(z, x));
    auto half = [](int16x4_t q) { return Four(vcvtq_n_f32_s32(vmovl_s16(q), 1)); };
    return ((half(t) * f - half(vadd_s16(w, t))) * f + half(slope)) * f + Four(vcvtq_f32_s32(vmovl_s16(x)));
  }
  auto floats = [](int16x4_t t) { return Four(vcvtq_f32_s32(vmovl_s16(t))); };
  Four mf = floats(m), xf = floats(x), yf = floats(y), zf = floats(z);
  Four slope = (yf - mf) * 0.5f;
  Four v = xf - yf, w = slope + v, t = w + v + (zf - xf) * 0.5f;
  return ((t * f - (w + t)) * f + slope) * f + xf;
}


inline Four cubic3(int16x4_t a, int16x4_t b, int16x4_t c, Four f) {
  int16x4_t m = a, x = b, y = c, z;
  asm volatile(
      "vtrn.16 %P0, %P1\n\t"
      "vtrn.16 %P2, %P3\n\t"
      "vtrn.32 %P0, %P2\n\t"
      "vtrn.32 %P1, %P3"
      : "+w"(m), "+w"(x), "+w"(y), "=&w"(z));
  auto slope = vsub_s16(y, m), v = vshl_n_s16(vsub_s16(x, y), 1);
  auto w = vadd_s16(slope, v), t = vadd_s16(vadd_s16(w, v), vsub_s16(z, x));
  auto half = [](int16x4_t q) { return Four(vcvtq_n_f32_s32(vmovl_s16(q), 1)); };
  return ((half(t) * f - half(vadd_s16(w, t))) * f + half(slope)) * f + Four(vcvtq_f32_s32(vmovl_s16(x)));
}

inline float32x4_t scaled_cubic(int16x4_t m, int16x4_t x, int16x4_t y, int16x4_t z, float32x4_t f) {
  const float32x2_t scale_half = {1.0f / 32767.0f, 0.5f};
  auto floats = [&](int16x4_t t) { return vmulq_lane_f32(vcvtq_f32_s32(vmovl_s16(t)), scale_half, 0); };
  const auto mf = floats(m), xf = floats(x), yf = floats(y), zf = floats(z);
  const auto slope = vmulq_lane_f32(vsubq_f32(yf, mf), scale_half, 1);
  const auto v = vsubq_f32(xf, yf);
  const auto w = vaddq_f32(slope, v);
  const auto a = vmlaq_lane_f32(vaddq_f32(w, v), vsubq_f32(zf, xf), scale_half, 1);
  const auto b = vmlsq_f32(vaddq_f32(w, a), a, f);
  return vmlaq_f32(xf, vmlsq_f32(slope, b, f), f);
}

struct SampleSteps {
  int32_t index[4];
  float32x4_t fraction;
};

__attribute__((always_inline)) inline SampleSteps advance_four(double& pos, double inc) {
  register float32x4_t fraction asm("q0");
  int32_t i0, i1, i2, i3;
  double p1, p2, p3, whole0, whole1, whole2, whole3;
  asm("vadd.f64 %P[p1], %P[pos], %P[inc]\n\t"
      "vcvt.s32.f64 s0, %P[pos]\n\t"
      "vadd.f64 %P[p2], %P[p1], %P[inc]\n\t"
      "vcvt.s32.f64 s1, %P[p1]\n\t"
      "vcvt.f64.s32 %P[w0], s0\n\t"
      "vadd.f64 %P[p3], %P[p2], %P[inc]\n\t"
      "vcvt.s32.f64 s2, %P[p2]\n\t"
      "vcvt.f64.s32 %P[w1], s1\n\t"
      "vsub.f64 %P[w0], %P[pos], %P[w0]\n\t"
      "vcvt.s32.f64 s3, %P[p3]\n\t"
      "vcvt.f64.s32 %P[w2], s2\n\t"
      "vsub.f64 %P[w1], %P[p1], %P[w1]\n\t"
      "vmov %[i0], %[i1], d0\n\t"
      "vcvt.f64.s32 %P[w3], s3\n\t"
      "vsub.f64 %P[w2], %P[p2], %P[w2]\n\t"
      "vmov %[i2], %[i3], d1\n\t"
      "vsub.f64 %P[w3], %P[p3], %P[w3]\n\t"
      "vcvt.f32.f64 s0, %P[w0]\n\t"
      "vcvt.f32.f64 s1, %P[w1]\n\t"
      "vadd.f64 %P[pos], %P[p3], %P[inc]\n\t"
      "vcvt.f32.f64 s2, %P[w2]\n\t"
      "vcvt.f32.f64 s3, %P[w3]"
      : [pos] "+&w"(pos), [f] "=&w"(fraction), [p1] "=&w"(p1), [p2] "=&w"(p2), [p3] "=&w"(p3),
        [w0] "=&w"(whole0), [w1] "=&w"(whole1), [w2] "=&w"(whole2), [w3] "=&w"(whole3), [i0] "=&r"(i0),
        [i1] "=&r"(i1), [i2] "=&r"(i2), [i3] "=&r"(i3)
      : [inc] "w"(inc));
  return {{i0, i1, i2, i3}, fraction};
}

template <bool Stereo>
__attribute__((always_inline)) inline int sample(const int16_t* pcm, double& pos, double inc, float* l, float* r, int n) {
  int i = 0;
  double at = pos;
  const int16_t* first = pcm - (Stereo ? 2 : 1);
  asm("" : "+r"(first));
  for (; i + 4 <= n; i += 4) {
    const auto steps = advance_four(at, inc);
    if constexpr (Stereo) {
      auto m = vld1q_s16(first + 2 * steps.index[0]), x = vld1q_s16(first + 2 * steps.index[1]);
      auto y = vld1q_s16(first + 2 * steps.index[2]), z = vld1q_s16(first + 2 * steps.index[3]);
      asm("vtrn.32 %q0, %q1\n\t"
          "vtrn.32 %q2, %q3\n\t"
          "vswp %f0, %e2\n\t"
          "vswp %f1, %e3"
          : "+w"(m), "+w"(x), "+w"(y), "+w"(z));
      const auto fraction = vzipq_f32(steps.fraction, steps.fraction);
      const auto low = scaled_cubic(vget_low_s16(m), vget_low_s16(x), vget_low_s16(y), vget_low_s16(z),
                                    fraction.val[0]);
      const auto high = scaled_cubic(vget_high_s16(m), vget_high_s16(x), vget_high_s16(y), vget_high_s16(z),
                                     fraction.val[1]);
      const auto channels = vuzpq_f32(low, high);
      vst1q_f32(l + i, channels.val[0]);
      vst1q_f32(r + i, channels.val[1]);
    } else {
      auto m = vld1_s16(first + steps.index[0]), x = vld1_s16(first + steps.index[1]);
      auto y = vld1_s16(first + steps.index[2]), z = vld1_s16(first + steps.index[3]);
      asm("vtrn.16 %P0, %P1\n\t"
          "vtrn.16 %P2, %P3\n\t"
          "vtrn.32 %P0, %P2\n\t"
          "vtrn.32 %P1, %P3"
          : "+w"(m), "+w"(x), "+w"(y), "+w"(z));
      const auto mono = scaled_cubic(m, x, y, z, steps.fraction);
      vst1q_f32(l + i, mono);
      vst1q_f32(r + i, mono);
    }
    perf::add(perf::kVectorSamplerFrames, 4);
  }
  pos = at;
  if (i < n) perf::add(perf::kScalarTailFrames, uint64_t(n - i));
  return i;
}

inline float maximum(float32x4_t v) {
  const auto pair = vmax_f32(vget_low_f32(v), vget_high_f32(v));
  return vget_lane_f32(vpmax_f32(pair, pair), 0);
}

inline void scale(float* l, float* r, int n, float from, float to) {
  const float step = (to - from) / float(n);
  const float32x4_t first = {1, 2, 3, 4};
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    auto index = vaddq_f32(first, vdupq_n_f32(float(i)));
    auto gain = vmlaq_n_f32(vdupq_n_f32(from), index, step);
    vst1q_f32(l + i, vmulq_f32(vld1q_f32(l + i), gain));
    vst1q_f32(r + i, vmulq_f32(vld1q_f32(r + i), gain));
    perf::add(perf::kVectorScaleFrames, 4);
  }
  if (i < n) perf::add(perf::kScalarTailFrames, uint64_t(n - i));
  for (; i < n; ++i) {
    const float gain = from + step * float(i + 1);
    l[i] *= gain;
    r[i] *= gain;
  }
}

template <bool Mono, bool Quantize = false>
inline float pan(const float* l, const float* r, float gl, float gr, float* left, float* right, int n,
                 float& peak) {
  static_assert(!Quantize || Mono);
  const float32x2_t gains = {gl, gr};
  auto left_peak = vdupq_n_f32(0), right_peak = left_peak;
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    auto a = vld1q_f32(l + i);
    if constexpr (Quantize) {
      auto scaled = vcvtq_s32_f32(vmulq_n_f32(a, -32767.0f));
      auto clipped = vqmovn_s32(vaddq_s32(scaled, vdupq_n_s32(1)));
      a = vcvtq_n_f32_s32(vmovl_s16(clipped), 15);
    }
    const auto b = Mono ? a : vld1q_f32(r + i);
    vst1q_f32(left + i, vmulq_lane_f32(a, gains, 0));
    vst1q_f32(right + i, vmulq_lane_f32(b, gains, 1));
    left_peak = vmaxq_f32(left_peak, vabsq_f32(a));
    if (!Mono) right_peak = vmaxq_f32(right_peak, vabsq_f32(b));
    perf::add(perf::kVectorPanFrames, 4);
  }
  if (i < n) perf::add(perf::kScalarTailFrames, uint64_t(n - i));
  const auto peaks = vpmax_f32(vmax_f32(vget_low_f32(left_peak), vget_high_f32(left_peak)),
                               vmax_f32(vget_low_f32(right_peak), vget_high_f32(right_peak)));
  const auto loudest = vmax_f32(vpmax_f32(peaks, peaks), vdup_n_f32(peak));
  peak = vget_lane_f32(loudest, 0);
  float meter = 0;
  if (!Mono) {
    const auto meters = vmul_f32(peaks, vabs_f32(gains));
    meter = vget_lane_f32(vpmax_f32(meters, meters), 0);
  }
  for (; i < n; ++i) {
    float a = l[i];
    if constexpr (Quantize) a = std::clamp(1 + int(a * -32767.0f), -32768, 32767) * (1.0f / 32768.0f);
    const float b = Mono ? a : r[i];
    left[i] = a * gl;
    right[i] = b * gr;
    peak = std::max(peak, std::max(std::fabs(a), std::fabs(b)));
    meter = std::max(meter, std::max(std::fabs(left[i]), std::fabs(right[i])));
  }
  return meter;
}

template <int Frames>
class Mixer {
  static_assert(Frames == 12);
  float32x4x3_t left_{}, right_{};

  void accumulate(const float32x4x3_t& l, const float32x4x3_t& r) {
    left_.val[0] = vaddq_f32(left_.val[0], l.val[0]);
    left_.val[1] = vaddq_f32(left_.val[1], l.val[1]);
    left_.val[2] = vaddq_f32(left_.val[2], l.val[2]);
    right_.val[0] = vaddq_f32(right_.val[0], r.val[0]);
    right_.val[1] = vaddq_f32(right_.val[1], r.val[1]);
    right_.val[2] = vaddq_f32(right_.val[2], r.val[2]);
  }

  static void send(float* bus, float32x4x2_t pair, float32x2_t gain) {
    vst1q_f32(bus, vmlaq_lane_f32(vld1q_f32(bus), pair.val[0], gain, 0));
    vst1q_f32(bus + 4, vmlaq_lane_f32(vld1q_f32(bus + 4), pair.val[1], gain, 0));
  }

  template <typename Voice>
  void add_frames(const Voice& voice, const float* left, const float* right, int n, float* chorus, float* delay,
                  float* reverb) {
    const auto l = vld1q_f32_x3(left), r = vld1q_f32_x3(right);
    accumulate(l, r);
    if (!voice.sends) return;
    const auto to_chorus = vld1_dup_f32(&voice.send_c), to_delay = vld1_dup_f32(&voice.send_d),
               to_reverb = vld1_dup_f32(&voice.send_r);
    auto send_all = [&](int offset, float32x4_t a, float32x4_t b) {
      const auto pair = vzipq_f32(a, b);
      send(chorus + offset, pair, to_chorus);
      send(delay + offset, pair, to_delay);
      send(reverb + offset, pair, to_reverb);
    };
    send_all(0, l.val[0], r.val[0]);
    if (n > 4) send_all(8, l.val[1], r.val[1]);
    if (n > 8) send_all(16, l.val[2], r.val[2]);
  }

 public:
  template <typename Voice>
  void add_dry(const Voice& voice) {
    accumulate(vld1q_f32_x3(voice.l), vld1q_f32_x3(voice.r));
  }

  float peak() const {
    const auto left = vmaxq_f32(vmaxq_f32(vabsq_f32(left_.val[0]), vabsq_f32(left_.val[1])), vabsq_f32(left_.val[2]));
    const auto right =
        vmaxq_f32(vmaxq_f32(vabsq_f32(right_.val[0]), vabsq_f32(right_.val[1])), vabsq_f32(right_.val[2]));
    return maximum(vmaxq_f32(left, right));
  }

  template <typename Voice>
  void add(const Voice& voice, int n, float* chorus, float* delay, float* reverb) {
    if (n == Frames) return add_frames(voice, voice.l, voice.r, Frames, chorus, delay, reverb);
    float left[Frames]{}, right[Frames]{};
    std::copy(voice.l, voice.l + n, left);
    std::copy(voice.r, voice.r + n, right);
    add_frames(voice, left, right, n, chorus, delay, reverb);
  }

  void write(float* out, int n) const {
    if (n == Frames) return write_segment(out, 0, Frames);
    float mixed[2 * Frames];
    write_segment(mixed, 0, Frames);
    std::copy(mixed, mixed + 2 * n, out);
  }

  float write_peak(float* out) const {
    write_segment(out, 0, Frames);
    return peak();
  }

  void write_segment(float* out, int start, int count) const {
    const auto left = left_, right = right_;
    for (int i = 0; i < count; i += 4) {
      const float32x4x2_t pair = {left.val[(start + i) / 4], right.val[(start + i) / 4]};
      vst2q_f32(out + 2 * i, pair);
    }
  }
};

template <typename Frame>
inline void unpack(const Frame* frames, float* out, float* aux, int n) {
  static_assert(sizeof(Frame) == 2 * sizeof(int16_t));
  for (int i = 0; i < n; i += 4) {
    int16x4x2_t pair;
    std::memcpy(&pair, frames + i, sizeof pair);
    auto channels = vuzp_s16(pair.val[0], pair.val[1]);
    vst1q_f32(out + i, vcvtq_n_f32_s32(vmovl_s16(channels.val[0]), 15));
    if (aux) vst1q_f32(aux + i, vcvtq_n_f32_s32(vmovl_s16(channels.val[1]), 15));
  }
}
}
