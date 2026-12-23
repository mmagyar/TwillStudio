#pragma once

namespace twill::perf_case {

inline constexpr int kHelperLaneRates[] = {48000, 32000, 24000};
inline constexpr int kHelperLaneMaxHelpers = 2;
inline constexpr const char* kHelperLaneScenes[] = {"steady", "automated", "rising-send"};
inline constexpr int kHelperLaneSceneCount = 3;
inline constexpr int kHelperLaneCallbackFrames[] = {1024, 1024, 512, 701, 11, 1, 960, 256, 97, 1024, 2048, 1023, 512, 95};
inline constexpr int kHelperLaneCallbackSizes = 14;
inline constexpr int kHelperLaneCallbacks = 42;
inline constexpr int kHelperLaneMaxFrames = 2048;

}
