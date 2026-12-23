#pragma once
#include <cstdint>

namespace twill::perf {

enum Counter : int {
  kCanvasFills = 0,
  kCanvasPixels,
  kEditorFrames,
  kRollRowBuilds,
  kRollRowComparisons,
  kRollNotesScanned,
  kRollNotesDrawn,
  kEngineBlocks,
  kEngineNotesStarted,
  kEngineVoiceRequests,
  kEngineSnapshotsSubmitted,
  kEngineSnapshotsDeleted,
  kPluckGroupedGrids,
  kPluckScalarGrids,
  kPluckGroupAttempts,
  kPluckFallbackWarmup,
  kPluckFallbackGate,
  kPluckFallbackQuiet,
  kPluckFallbackRing,
  kPluckFallbackTail,
  kPluckFallbackRetry,
  kPluckFallbackUnsupported,
  kPluckFallbackTrigger,
  kPluckFallbackNoise,
  kPluckFallbackUnprepared,
  kPluckFallbackParams,
  kPluckFallbackRatio,
  kPluckFallbackNoiseAmount,
  kPluckFallbackMoving,
  kPluckFallbackShort,
  kVectorSamplerFrames,
  kVectorPanFrames,
  kVectorScaleFrames,
  kVectorPadFrames,
  kVectorWavetableVoiceBlocks,
  kScalarTailFrames,
  kParameterSetupEvaluations,
  kMacroParamEvaluations,
  kFilterCoefficientEvaluations,
  kWetMixDispatches,
  kEffectDispatches,
  kCounterCount,
};

#ifdef TWILL_PERF_COUNTERS
void add(Counter counter, uint64_t n = 1);
uint64_t read(Counter counter);
void reset();
#else
inline void add(Counter, uint64_t = 1) {}
inline uint64_t read(Counter) { return 0; }
inline void reset() {}
#endif

}  // namespace twill::perf
