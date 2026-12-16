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

template <bool Scale, bool Packed = false>
inline Four cubic(int16x4_t a, int16x4_t b, int16x4_t c, int16x4_t d, Four f) {
  if constexpr (Scale) {
    auto ab = vtrn_s16(a, b);
    auto cd = vtrn_s16(c, d);
    auto even = vtrn_s32(vreinterpret_s32_s16(ab.val[0]), vreinterpret_s32_s16(cd.val[0]));
    auto odd = vtrn_s32(vreinterpret_s32_s16(ab.val[1]), vreinterpret_s32_s16(cd.val[1]));
    auto floats = [](int32x2_t t) { return Four(vcvtq_f32_s32(vmovl_s16(vreinterpret_s16_s32(t)))); };
    Four m = floats(even.val[0]), x = floats(odd.val[0]), y = floats(even.val[1]), z = floats(odd.val[1]);
    constexpr float scale = 1.0f / 32767.0f;
    m = m * scale;
    x = x * scale;
    y = y * scale;
    z = z * scale;
    Four slope = (y - m) * 0.5f;
    Four v = x - y, w = slope + v, t = w + v + (z - x) * 0.5f;
    return ((t * f - (w + t)) * f + slope) * f + x;
  }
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
template <bool Stereo>
inline int sample(const int16_t* pcm, double& pos, double inc, float* l, float* r, int n) {
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    float32x4_t t;
    int16x4_t a[4], b[4];
    for (int k = 0; k < 4; ++k) {
      int index = int(pos);
      t[k] = float(pos - index);
      if constexpr (Stereo) {
        auto pair = vld2_s16(pcm + 2 * (index - 1));
        a[k] = pair.val[0];
        b[k] = pair.val[1];
      } else {
        a[k] = vld1_s16(pcm + index - 1);
      }
      pos += inc;
    }
    auto left = cubic<true>(a[0], a[1], a[2], a[3], t);
    auto right = Stereo ? cubic<true>(b[0], b[1], b[2], b[3], t) : left;
    vst1q_f32(l + i, left.v);
    vst1q_f32(r + i, right.v);
    perf::add(perf::kVectorSamplerFrames, 4);
  }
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
  auto input = vdupq_n_f32(peak);
  auto output = vdupq_n_f32(0);
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    auto a = vld1q_f32(l + i);
    if constexpr (Quantize) {
      auto scaled = vcvtq_s32_f32(vmulq_n_f32(a, -32767.0f));
      auto clipped = vqmovn_s32(vaddq_s32(scaled, vdupq_n_s32(1)));
      a = vcvtq_n_f32_s32(vmovl_s16(clipped), 15);
    }
    const auto b = Mono ? a : vld1q_f32(r + i);
    const auto x = vmulq_n_f32(a, gl);
    const auto y = vmulq_n_f32(b, gr);
    vst1q_f32(left + i, x);
    vst1q_f32(right + i, y);
    input = vmaxq_f32(input, vabsq_f32(a));
    if (!Mono) {
      input = vmaxq_f32(input, vabsq_f32(b));
      output = vmaxq_f32(output, vmaxq_f32(vabsq_f32(x), vabsq_f32(y)));
    }
    perf::add(perf::kVectorPanFrames, 4);
  }
  if (i < n) perf::add(perf::kScalarTailFrames, uint64_t(n - i));
  peak = maximum(input);
  float meter = maximum(output);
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
  static_assert(Frames % 4 == 0);
  float32x4_t left_[Frames / 4]{}, right_[Frames / 4]{};

 public:
  template <typename Voice>
  void add_dry(const Voice& voice) {
    for (int i = 0; i < Frames / 4; ++i) {
      left_[i] = vaddq_f32(left_[i], vld1q_f32(voice.l + i * 4));
      right_[i] = vaddq_f32(right_[i], vld1q_f32(voice.r + i * 4));
    }
  }

  float peak() const {
    auto p = vdupq_n_f32(0);
    for (int i = 0; i < Frames / 4; ++i) {
      p = vmaxq_f32(p, vabsq_f32(left_[i]));
      p = vmaxq_f32(p, vabsq_f32(right_[i]));
    }
    return maximum(p);
  }

  template <typename Voice>
  void add(const Voice& voice, int n, float* chorus, float* delay, float* reverb) {
    for (int i = 0; i < Frames / 4; ++i) {
      if (i * 4 >= n) break;
      auto load = [&](const float* samples) {
        if (i * 4 + 4 <= n) return vld1q_f32(samples + i * 4);
        auto tail = vdupq_n_f32(0);
        for (int j = 0; j < n - i * 4; ++j) tail[j] = samples[i * 4 + j];
        return tail;
      };
      auto l = load(voice.l), r = load(voice.r);
      left_[i] = vaddq_f32(left_[i], l);
      right_[i] = vaddq_f32(right_[i], r);
      if (!voice.sends) continue;
      auto pair = vzipq_f32(l, r);
      for (int h = 0; h < 2; ++h) {
        auto send = [&](float* bus, float gain) {
          auto* p = bus + i * 8 + h * 4;
          vst1q_f32(p, vmlaq_n_f32(vld1q_f32(p), pair.val[h], gain));
        };
        send(chorus, voice.send_c);
        send(delay, voice.send_d);
        send(reverb, voice.send_r);
      }
    }
  }

  void write(float* out, int n) const {
    int i = 0;
    for (; i + 4 <= n; i += 4) {
      float32x4x2_t pair = {left_[i / 4], right_[i / 4]};
      vst2q_f32(out + 2 * i, pair);
    }
    for (; i < n; ++i) {
      out[2 * i] = left_[i / 4][i % 4];
      out[2 * i + 1] = right_[i / 4][i % 4];
    }
  }

  float write_peak(float* out, int n) const {
    auto p = vdupq_n_f32(0);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
      float32x4x2_t pair = {left_[i / 4], right_[i / 4]};
      vst2q_f32(out + 2 * i, pair);
      p = vmaxq_f32(p, vabsq_f32(left_[i / 4]));
      p = vmaxq_f32(p, vabsq_f32(right_[i / 4]));
    }
    for (; i < n; ++i) {
      const float l = left_[i / 4][i % 4], r = right_[i / 4][i % 4];
      out[2 * i] = l;
      out[2 * i + 1] = r;
      p = vmaxq_f32(p, vdupq_n_f32(std::max(std::fabs(l), std::fabs(r))));
    }
    return maximum(p);
  }

  void write_segment(float* out, int start, int count) const {
    for (int i = 0; i < count; i += 4) {
      float32x4x2_t pair = {left_[(start + i) / 4], right_[(start + i) / 4]};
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
