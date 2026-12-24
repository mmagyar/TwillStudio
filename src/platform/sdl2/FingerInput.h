#pragma once
#include <SDL.h>

#include <algorithm>
#include <vector>

#include "platform/Platform.h"

namespace twill {

class FingerInput {
 public:
  explicit FingerInput(SDL_TouchID screen = 0) : screen_(screen) {}

  bool take(const SDL_Event& e, Size display, PointerEvent& p) {
    if (e.type != SDL_FINGERDOWN && e.type != SDL_FINGERUP && e.type != SDL_FINGERMOTION) return false;
    if (!on_screen(e.tfinger.touchId)) return false;
    p.source = PointerEvent::Touch;
    p.type = e.type == SDL_FINGERDOWN ? PointerEvent::Down : e.type == SDL_FINGERUP ? PointerEvent::Up : PointerEvent::Move;
    p.id = int(e.tfinger.fingerId & 0x7fffffff) + 1;
    p.x = std::clamp(int(e.tfinger.x * display.w), 0, display.w - 1);
    p.y = std::clamp(int(e.tfinger.y * display.h), 0, display.h - 1);
    const auto same = std::find_if(down_.begin(), down_.end(), [&](const PointerEvent& d) { return d.id == p.id; });
    if (p.type == PointerEvent::Up) {
      if (same != down_.end()) down_.erase(same);
    } else if (same != down_.end()) {
      *same = p;
    } else if (p.type == PointerEvent::Down) {
      down_.push_back(p);
    }
    return true;
  }

  void cancel(std::vector<PointerEvent>& out) {
    for (PointerEvent& p : down_) {
      p.type = PointerEvent::Cancel;
      out.push_back(p);
    }
    down_.clear();
  }

 private:
  bool on_screen(SDL_TouchID id) const {
    return screen_ ? id == screen_ : SDL_GetTouchDeviceType(id) == SDL_TOUCH_DEVICE_DIRECT;
  }

  SDL_TouchID screen_;
  std::vector<PointerEvent> down_;
};

}  // namespace twill
