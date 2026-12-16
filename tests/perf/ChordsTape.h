#pragma once
#include <cstdint>

namespace twill::perf_case {

constexpr int kChordsCases = 4;
constexpr int kChordsVoices = 3;
constexpr int kChordsBlock = 12;
constexpr int kChordsMainBlocks = 4000;
constexpr int kChordsMainFrames = kChordsMainBlocks * kChordsBlock;
constexpr int kChordsContinuationBlocks = 86;
constexpr int kChordsContinuationFrames = kChordsContinuationBlocks * kChordsBlock;
constexpr int kChordsTotalBlocks = kChordsMainBlocks + kChordsContinuationBlocks;

constexpr uint8_t kChordsNoteOn = 1;
constexpr uint8_t kChordsNoteOff = 2;
constexpr uint8_t kChordsLegatoOn = 4;
constexpr uint8_t kChordsNewSpan = 1;

struct ChordsBlock {
  float note[kChordsVoices];
  float harmonics, timbre, morph, decay, lpg_colour;
  float gl[kChordsVoices], gr[kChordsVoices];
  uint8_t events[kChordsVoices];
  uint8_t flags;
  uint8_t pad[4];
};

static_assert(sizeof(ChordsBlock) == 64, "Chords tape records must stay 64 bytes");

}  // namespace twill::perf_case
