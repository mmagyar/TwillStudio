#pragma once

#include <algorithm>
#include <initializer_list>

#include "model/Project.h"

namespace twill_tests {

inline twill::Project metal_bach_song(twill::Track drums) {
  using namespace twill;
  constexpr Tick Q = kTicksPerQuarter, S = Q / 4, BAR = 4 * Q;
  constexpr int kBars = 16, kFugueBar = 4, kSequenceBar = 8, kBothBar = 12;
  constexpr int kRest = 0;

  Project p;
  p.name = "Toccata in Overdrive";
  p.tempo = 144;
  p.key = 2;
  p.scale = ScaleType::Minor;
  p.loop_start = 0;
  p.loop_end = kBars * BAR;
  p.mix.comp_threshold = 0.45f;

  enum { Drums, LeftGuitar, RightGuitar, Bass, Organ, Harpsichord, Lead, Harmony };
  drums.level = 0.75f;
  drums.tone.drive = 0.15f;
  p.tracks.push_back(drums);
  auto add = [&](const char* name, int engine, int voices, float level, float pan, FilterType filter, float cutoff,
                 float resonance, float drive) -> Track& {
    Track t;
    t.name = name;
    t.colour = uint32_t(p.tracks.size() % 8);
    t.macro.engine = engine;
    t.macro.decay = 0.8f;
    t.voices = voices;
    t.level = level;
    t.pan = pan;
    t.tone.filter = filter;
    t.tone.cutoff = cutoff;
    t.tone.resonance = resonance;
    t.tone.drive = drive;
    p.tracks.push_back(t);
    return p.tracks.back();
  };
  add("Guitar left", 13, 4, 0.2f, -0.7f, FilterType::LowPass, 0.62f, 0.2f, 0.9f).macro.timbre = 0.6f;
  add("Guitar right", 13, 4, 0.2f, 0.7f, FilterType::BandPass, 0.55f, 0.15f, 1.0f).macro.timbre = 0.7f;
  add("Bass", 8, 1, 0.4f, 0, FilterType::LowPass, 0.5f, 0.1f, 0.5f);
  Track& organ = add("Organ", 6, 4, 0.16f, 0, FilterType::LowHighPass, 0.75f, 0, 0.3f);
  organ.tone.hp_cutoff = 0.25f;
  organ.send_reverb = 0.45f;
  organ.send_chorus = 0.2f;
  Track& harpsichord = add("Harpsichord", 19, 4, 0.3f, -0.25f, FilterType::HighPass, 0.35f, 0.1f, 0.35f);
  harpsichord.send_reverb = 0.25f;
  Track& lead = add("Lead", 13, 3, 0.24f, 0.15f, FilterType::LowPass, 0.72f, 0.3f, 1.0f);
  lead.macro.timbre = 0.8f;
  lead.send_delay = 0.25f;
  lead.send_reverb = 0.2f;
  Track& harmony = add("Harmony", 13, 3, 0.2f, 0.4f, FilterType::LowPass, 0.7f, 0.3f, 0.9f);
  harmony.macro.timbre = 0.75f;
  harmony.send_delay = 0.25f;

  for (int track = 0; track < int(p.tracks.size()); ++track) {
    const Clip& clip = p.add_clip(track, kBars * BAR);
    p.tracks[size_t(track)].arrangement.push_back({0, clip.id, 0, clip.length});
  }
  auto note = [&](int track, Tick start, int pitch, Tick length, int velocity) {
    Clip& clip = p.clips[size_t(track)];
    Note n;
    n.id = clip.next_note_id++;
    n.start = start;
    n.pitch = uint8_t(pitch);
    n.length = std::max<Tick>(1, length - 1);
    n.velocity = uint8_t(velocity);
    clip.notes.push_back(n);
  };
  auto sixteenths = [&](int track, Tick at, std::initializer_list<int> pitches, int shift, int velocity) {
    int step = 0;
    for (int pitch : pitches) {
      if (pitch != kRest) note(track, at + step * S, pitch + shift, S, step % 4 ? velocity - 15 : velocity);
      ++step;
    }
  };
  auto power_chord = [&](Tick at, int root, Tick length, int velocity) {
    for (int track : {int(LeftGuitar), int(RightGuitar)})
      for (int interval : {0, 7, 12}) note(track, at, root + interval, length, velocity);
    note(Bass, at, root - 12, length, velocity);
  };
  auto organ_chord = [&](Tick at, std::initializer_list<int> pitches, Tick length) {
    for (int pitch : pitches) note(Organ, at, pitch, length, 90);
  };
  enum { Kick = 36, Snare = 38, HatClosed = 42, HatOpen = 46, TomHigh = 48, TomMid = 45, TomLow = 41, Crash = 49 };

  for (int bar : {0, 2}) {
    const int octave = bar == 0 ? 0 : -12;
    const Tick at = bar * BAR;
    for (int track : {int(Lead), int(Harmony), int(Organ), int(Harpsichord)}) {
      const int shift = octave - (track == Harmony || track == Organ ? 12 : 0);
      note(track, at, 81 + shift, S / 2, 110);
      note(track, at + S / 2, 79 + shift, S / 2, 100);
      note(track, at + S, 81 + shift, 7 * S, 120);
      sixteenths(track, at + 10 * S, {79, 77, 76, 74}, shift, 110);
      note(track, at + 14 * S, 73 + shift, 2 * S, 115);
      note(track, at + BAR, 74 + shift, 10 * S, 120);
    }
    note(Drums, at + S, Crash, S, 115);
    note(Drums, at + S, Kick, S, 120);
    power_chord(at + BAR, 38, 4 * S, 120);
    power_chord(at + BAR + 8 * S, 37, 4 * S, 115);
    power_chord(at + BAR + 12 * S, 38, 4 * S, 120);
    organ_chord(at + BAR, {50, 61, 64, 67}, 8 * S);
    organ_chord(at + BAR + 8 * S, {50, 62, 65, 69}, 8 * S);
    note(Drums, at + BAR, Crash, S, 120);
    for (int step = 8; step < 16; ++step) {
      note(Drums, at + BAR + step * S, Kick, S, 105);
      note(Drums, at + BAR + step * S, step < 11 ? TomHigh : step < 14 ? TomMid : TomLow, S, 90 + step);
    }
  }

  struct Bar {
    int root;
    std::initializer_list<int> organ;
    std::initializer_list<int> arpeggio;
  };
  const Bar bars[] = {
      {38, {50, 57, 62, 65}, {74, 77, 81, 77}}, {43, {50, 55, 58, 62}, {74, 79, 82, 79}},
      {36, {48, 55, 60, 64}, {72, 76, 79, 76}}, {41, {48, 53, 57, 60}, {72, 77, 81, 77}},
      {46, {46, 53, 58, 62}, {70, 74, 77, 74}}, {40, {52, 55, 58, 62}, {70, 76, 79, 76}},
      {45, {49, 52, 57, 61}, {69, 73, 76, 79}}, {38, {50, 53, 57, 62}, {69, 74, 77, 81}},
  };
  auto rhythm = [&](Tick at, int root) {
    for (int beat = 0; beat < 4; ++beat) {
      power_chord(at + beat * Q, root, 2 * S, beat ? 105 : 120);
      power_chord(at + beat * Q + 2 * S, root, S, 90);
      power_chord(at + beat * Q + 3 * S, root, S, 95);
    }
  };
  auto beat = [&](Tick at, bool crash, bool fill) {
    for (int step = 0; step < 16; ++step) {
      note(Drums, at + step * S, Kick, S, step % 4 ? 90 : 115);
      if (step % 8 == 4) note(Drums, at + step * S, Snare, S, 120);
      if (step % 2 == 0 && !(fill && step >= 12))
        note(Drums, at + step * S, step == 14 ? HatOpen : HatClosed, S, step % 4 ? 75 : 95);
    }
    if (crash) note(Drums, at, Crash, S, 120);
    if (fill)
      for (int step = 12; step < 16; ++step)
        note(Drums, at + step * S, step < 14 ? TomHigh : step < 15 ? TomMid : TomLow, S, 105);
  };

  auto subject = [&](int track, Tick at, int shift) {
    sixteenths(track, at, {kRest, 69, 67, 69, 65, 69, 64, 69, 62, 69, 61, 69, 62, 69, 64, 69}, shift, 115);
    sixteenths(track, at + BAR, {65, 69, 57, 69, 59, 69, 61, 69, 62, 69, 64, 69, 65, 69, 67, 69}, shift, 115);
  };
  for (int bar = kFugueBar; bar < kBars; ++bar) {
    const Tick at = bar * BAR;
    beat(at, bar % 4 == 0, bar % 4 == 3);
    if (bar >= kSequenceBar) {
      const Bar& now = bars[(bar - kSequenceBar) % 8];
      rhythm(at, now.root);
      organ_chord(at, now.organ, BAR);
      for (int step = 0; step < 16; ++step)
        note(Harpsichord, at + step * S, now.arpeggio.begin()[step % 4] + (step % 8 < 4 ? 0 : 12), 2 * S,
             step % 4 ? 85 : 105);
    } else {
      const Bar& now = bars[bar % 2 ? 6 : bar - kFugueBar];
      rhythm(at, now.root);
      organ_chord(at, now.organ, BAR);
    }
  }
  subject(Lead, kFugueBar * BAR, 12);
  subject(Lead, (kFugueBar + 2) * BAR, 12);
  subject(Harmony, (kFugueBar + 2) * BAR, 0);
  subject(Harpsichord, kFugueBar * BAR, 0);
  subject(Harpsichord, (kFugueBar + 2) * BAR, 12);
  for (int bar = kSequenceBar; bar < kBothBar; ++bar) {
    const Bar& now = bars[(bar - kSequenceBar) % 8];
    for (int half = 0; half < 2; ++half)
      for (int voice = 0; voice < 2; ++voice)
        note(voice ? Harmony : Lead, bar * BAR + half * 2 * Q, now.arpeggio.begin()[half ? 2 : 0] + (voice ? -12 : 0),
             2 * Q, 115);
  }
  for (int bar = kBothBar; bar < kBars; ++bar) {
    const Bar& now = bars[(bar - kSequenceBar) % 8];
    for (int step = 0; step < 16; ++step) {
      const int tone = step % 8 < 4 ? step % 4 : 3 - step % 4;
      note(Lead, bar * BAR + step * S, now.arpeggio.begin()[tone] + 12, S, step % 4 ? 100 : 120);
      note(Harmony, bar * BAR + step * S, now.arpeggio.begin()[(tone + 1) % 4], S, step % 4 ? 90 : 110);
    }
  }

  for (Clip& clip : p.clips) clip.sort();
  return p;
}

}
