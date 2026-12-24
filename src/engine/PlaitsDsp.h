#pragma once
#include "engine/PlaitsVoice.h"

namespace twill {

template <int Rate>
struct PlaitsDsp {
  static void create(PlaitsVoice& v);
  static void destroy(PlaitsVoice& v);
  static void silence_strings(PlaitsVoice& v);
  static float loudest_gate_gain(const PlaitsVoice& v);
  static void render_span(PlaitsVoice& v, const MacroParams& p, float* out, void* pending, bool repeat);
  static void render_block(PlaitsVoice& v, const MacroParams& p, bool with_aux);
#ifdef TWILL_VITA_NEON
  static bool run_strings(PlaitsVoice& v, float* dst, int blocks);
  static int string_reject_reason(const PlaitsVoice& v);
  static bool run_group(WaveState& waves, PlaitsVoice** voices, int count, int grids, const float* gl, const float* gr,
                        float* (*left)[4], float* (*right)[4], float (*peak)[4], ToneLanes* tone);
  static void render_group(WaveState& waves, PlaitsVoice** voices, MacroParams** params, int count,
                           float* gl, float* gr, float* (*left)[4], float* (*right)[4], float (*peak)[4], bool repeat, ToneLanes* tone);
#endif
};

extern template struct PlaitsDsp<24000>;
extern template struct PlaitsDsp<32000>;

#ifdef TWILL_VITA_NEON
inline bool runs_ahead(int engine) { return engine == 6 || engine == 8 || engine == 19; }

inline bool same_synth_params(const MacroParams& a, const MacroParams& b) {
  return a.engine == b.engine && a.note == b.note && a.harmonics == b.harmonics && a.timbre == b.timbre &&
         a.morph == b.morph && a.decay == b.decay && a.lpg_colour == b.lpg_colour && a.fm_amount == b.fm_amount &&
         a.timbre_amount == b.timbre_amount && a.morph_amount == b.morph_amount && a.use_lpg == b.use_lpg &&
         a.level == b.level && a.envelope == b.envelope;
}
#endif

}
