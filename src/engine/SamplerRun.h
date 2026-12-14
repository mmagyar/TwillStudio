#pragma once
#include <cstdint>

#include "engine/Interpolation.h"
#ifdef TWILL_VITA_NEON
#include "engine/Neon.h"
#endif

namespace twill {

__attribute__((always_inline)) inline int render_sample_run(const int16_t* pcm, int channels, double& pos,
                                                           double inc, float* l, float* r, int n) {
  constexpr float kScale = 1.0f / 32767.0f;
  int i = 0;
#ifdef TWILL_VITA_NEON
  i = channels == 1 ? neon::sample<false>(pcm, pos, inc, l, r, n)
                    : neon::sample<true>(pcm, pos, inc, l, r, n);
#endif
  if (channels == 1) {
    for (; i < n; ++i) {
      const int i0 = int(pos);
      const float t = float(pos - i0);
      const int16_t* p = pcm + (i0 - 1);
      l[i] = r[i] = hermite4(p[0] * kScale, p[1] * kScale, p[2] * kScale, p[3] * kScale, t);
      pos += inc;
    }
  } else {
    for (; i < n; ++i) {
      const int i0 = int(pos);
      const float t = float(pos - i0);
      const int16_t* p = pcm + 2 * (i0 - 1);
      l[i] = hermite4(p[0] * kScale, p[2] * kScale, p[4] * kScale, p[6] * kScale, t);
      r[i] = hermite4(p[1] * kScale, p[3] * kScale, p[5] * kScale, p[7] * kScale, t);
      pos += inc;
    }
  }
  return i;
}

}  // namespace twill
