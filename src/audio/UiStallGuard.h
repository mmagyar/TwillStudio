#pragma once
#include <atomic>
#include <cstdint>

namespace twill {

constexpr bool ui_frame_stalled(uint32_t frame_start_ms, uint32_t now_ms) {
  constexpr uint32_t limit_ms = 50;
  return now_ms - frame_start_ms >= limit_ms;
}

constexpr bool ui_frame_blocked(uint32_t frame_start_ms, uint32_t now_ms) {
  constexpr uint32_t limit_ms = 200;
  return now_ms - frame_start_ms >= limit_ms;
}

class UiStallGuard {
 public:
  template <typename Lower>
  void frame_started(uint32_t now_ms, Lower lower) {
    frame_start_ms_.store(now_ms);
    if (raised_.exchange(false)) lower();
  }

  template <typename Clock, typename Raise>
  void audio_block(Clock now_ms, Raise raise) {
    const uint32_t frame_start_ms = frame_start_ms_.load();
    if (!ui_frame_stalled(frame_start_ms, now_ms())) return;
    raise();
    raised_.store(true);
  }

  template <typename Clock>
  bool yield_before_block(Clock now_ms, bool audio_behind) const {
    const uint32_t frame_start_ms = frame_start_ms_.load();
    return audio_behind && ui_frame_blocked(frame_start_ms, now_ms());
  }

 private:
  std::atomic<uint32_t> frame_start_ms_{0};
  std::atomic<bool> raised_{false};
};

}
