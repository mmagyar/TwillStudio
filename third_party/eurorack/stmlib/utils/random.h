// Copyright 2012 Emilie Gillet.
//
// Author: Emilie Gillet (emilie.o.gillet@gmail.com)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
// 
// See http://creativecommons.org/licenses/MIT/ for more information.
//
// -----------------------------------------------------------------------------
//
// Fast 16-bit pseudo random number generator.

#ifndef STMLIB_UTILS_RANDOM_H_
#define STMLIB_UTILS_RANDOM_H_

#include "stmlib/stmlib.h"
#ifdef TWILL_VITA_NEON
#include <arm_neon.h>
#endif

namespace stmlib {

class Random {
 public:
  static inline uint32_t state() { return rng_state_; }

  static inline void Seed(uint32_t seed) {
    rng_state_ = seed;
  }

  static inline uint32_t GetWord() {
    return Advance(rng_state_);
  }
  
  static inline int16_t GetSample() {
    return static_cast<int16_t>(GetWord() >> 16);
  }

  static inline float GetFloat() {
    return GetFloat(rng_state_);
  }

#ifdef TWILL_VITA_NEON
  template <size_t N>
  static inline uint32x4_t ParallelSeeds(uint32_t state) {
    constexpr auto jump = [](uint32_t x, size_t count) {
      for (size_t i = 0; i < count; ++i) x = 1664525u * x + 1013904223u;
      return x;
    };
    constexpr uint32x4_t offset = {0, jump(0, N), jump(0, 2 * N), 0};
    constexpr uint32x4_t scale = {1, jump(1, N) - offset[1], jump(1, 2 * N) - offset[2], 0};
    return vmlaq_n_u32(offset, scale, state);
  }

  static inline float32x4_t ParallelFloat(uint32x4_t& state) {
    state = vmlaq_n_u32(vdupq_n_u32(1013904223u), state, 1664525u);
    return vcvtq_n_f32_u32(state, 32);
  }

  static inline float32x4_t Four(uint32_t& state) {
    constexpr uint32_t a = 1664525u, b = 1013904223u;
    constexpr uint32_t b2 = b * a + b, b3 = b2 * a + b;
    const uint32x4_t multiplier = {a, a * a, a * a * a, a * a * a * a};
    const uint32x4_t add = {b, b2, b3, b3 * a + b};
    auto values = vmlaq_n_u32(add, multiplier, state);
    state = vgetq_lane_u32(values, 3);
    return vcvtq_n_f32_u32(values, 32);
  }
#endif

  static inline float GetFloat(uint32_t& state) {
    return static_cast<float>(Advance(state)) / 4294967296.0f;
  }

 private:
  static inline uint32_t Advance(uint32_t& state) {
    state = state * 1664525u + 1013904223u;
    return state;
  }

#ifdef __vita__
  inline static thread_local uint32_t rng_state_ = 0x21;
#else
  static thread_local uint32_t rng_state_;
#endif

  DISALLOW_COPY_AND_ASSIGN(Random);
};

}  // namespace stmlib

#endif  // STMLIB_UTILS_RANDOM_H_
