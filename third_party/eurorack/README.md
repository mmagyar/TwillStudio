# Vendored eurorack code

The macro-oscillator DSP and the parts of `stmlib` it uses, copied from Emilie Gillet's eurorack
repository, keeping their original paths, and unmodified except for the changes listed below:

- `plaits/` from https://github.com/pichenettes/eurorack at commit `f4cfa76` (2026-10-12): `plaits/dsp/`,
  `plaits/resources.{h,cc}` and `plaits/user_data.h`. Only the files the DSP needs.
- `clouds/` from the same eurorack commit: `clouds/dsp/fx/reverb.h`, `clouds/dsp/fx/fx_engine.h` and
  `clouds/dsp/frame.h`, the reverb used for the send effect.
- `stmlib/` from https://github.com/pichenettes/stmlib at commit `e3bd7c9` (2023-05-30), the commit the
  eurorack repository pins: 13 headers plus `dsp/units.cc` and `utils/random.cc`.

Licence: MIT (the STM32 projects in that repository), see `LICENSE` here and `stmlib/LICENSE`; every
file also carries its own notice.

Two small local changes are marked "Twill Studio" in the code. `stmlib::Random`'s state is one per thread
(`thread_local`) instead of one for the program, so voices rendering on several threads don't share
it; each `PlaitsVoice` keeps its own and puts it in place while it renders. And the chiptune engine can restart its arpeggio
(`ChiptuneEngine::restart_arpeggio()`, reached through `Voice::chiptune_engine()`), so that each note
begins on its own pitch. Upstream, every trigger steps the arpeggio on from wherever it was.

`Voice::loudest_gate_gain()` and `LPGEnvelope::loudest_gain()` report the most the low-pass gate can still let through, so the engine can stop rendering a decayed voice.

A third change lets `plaits/dsp/` run at 24 and 32 kHz. The build compiles those sources again for each
rate with `PLAITS_SAMPLE_RATE` set and `src/engine/PlaitsRate.h` included first, which renames the
namespace to `plaits_24000` or `plaits_32000`. `plaits/resources.cc`, its tables and `stmlib/` are
compiled once and shared. At the default of 48000 every added factor folds to 1, so the code and its output
stay the same. The edits:

- `dsp.h` defines the rate, `kRateRatio` (rate / 48000), `kPeriodRatio` (its inverse), and
  `ScaleDecay`, `ScaleCoefficient`, `ScaleNoise` and `ScaleLength` for per-sample decays, one-pole
  coefficients, white noise and lengths in samples.
- Constants given per sample are scaled with them: `envelope.h`, `voice.h`, `fx/{diffuser,ensemble}.h`,
  `noise/particle.h`, `physical_modelling/{modal_voice,resonator,string_voice,string}.cc`, `string.h`,
  `drums/*.h`, `speech/*.cc`, and the string, modal, noise, particle, chord, additive, FM, wavetable, swarm,
  chiptune, string machine and VCF engines. `stmlib/dsp/limiter.h` takes its rise and fall as parameters.
- The limits that thin a sound as its pitch rises follow the pitch in Hz: `waveshaping_engine.cc`,
  `wave_terrain_engine.cc`, `chord_engine.cc`, `string_machine_engine.cc`, `wavetable_engine.cc`,
  `grain_engine.cc`, `bass_drum_engine.cc`, `phase_distortion_engine.cc`, `oscillator/wavetable_oscillator.h`, and
  the sine pair in `oscillator/sine_oscillator.h` that draws the wave terrain path. The other sines there keep fading
  out at a quarter of the rate, so Swarm's sines are silent from 6 kHz at 24 kHz and 8 kHz at 32 kHz.
- `kMaxFrequency` in `oscillator/oscillator.h` stays at a quarter of the rate. Above it a saw's second harmonic
  aliases into the audible band at -15 dB, and the pulse-width limits (`2 * frequency` to `1 - 2 * frequency`) have no
  valid range.
- `string.cc` corrects the loop's length for the damping filter's smaller delay near the lower Nyquist.
- `string_engine.cc` keeps its assembly in the 48 kHz build; the other rates use its NEON intrinsics.

Built with `-DTEST`, which swaps 32-bit ARM inline assembly for portable C and makes
`plaits/user_data.h` return no user data (the six-op FM engines then use their built-in DX7 banks).

The upstream README asks that derivative works not use the "Mutable Instruments" name (a registered
trademark) and recommends not keeping the original module names. The app's user-facing names for this
instrument and its engines must follow that; the code keeps the upstream names internally.
