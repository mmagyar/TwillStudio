#include <SDL.h>

#include <cstdio>
#include <vector>

#include "app/App.h"
#include "app/ArrangementView.h"
#include "app/MixerView.h"
#include "app/PianoRollView.h"
#include "gfx/Canvas.h"
#include "platform/null/NullPlatform.h"
#include "platform/sdl2/FingerInput.h"

namespace {

int failures = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      std::printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

constexpr int kWidth = 960, kHeight = 544;
constexpr SDL_TouchID kFront = 1, kRear = 2;

struct Vita {
  twill::NullPlatform platform{kWidth, kHeight, 1.5f};
  twill::App app{platform};
  twill::Canvas canvas;
  twill::FingerInput fingers{kFront};

  Vita() {
    canvas.resize(kWidth, kHeight);
    app.start();
    frame();
  }
  ~Vita() { app.stop(); }

  void frame(uint32_t held = 0) {
    platform.set_held(held);
    platform.advance_ms(16);
    twill::InputState in;
    platform.poll_input(in);
    app.frame(in, canvas);
  }
  void press(uint32_t button) {
    frame(button);
    frame();
  }
  void send(const SDL_Event& e) {
    twill::PointerEvent p;
    if (fingers.take(e, {kWidth, kHeight}, p)) platform.pointer.push_back(p);
  }
  void finger(Uint32 type, float x, float y, SDL_TouchID device = kFront, SDL_FingerID id = 0) {
    SDL_Event e{};
    e.type = type;
    e.tfinger.touchId = device;
    e.tfinger.fingerId = id;
    e.tfinger.x = x;
    e.tfinger.y = y;
    send(e);
  }
  void made_up_mouse(Uint32 type, const twill::Rect& r) {
    SDL_Event e{};
    e.type = type;
    e.button.which = SDL_TOUCH_MOUSEID;
    e.button.button = SDL_BUTTON_LEFT;
    e.button.x = r.x + r.w / 2;
    e.button.y = r.y + r.h / 2;
    send(e);
  }
  static float across(const twill::Rect& r) { return (r.x + r.w / 2 + 0.5f) / kWidth; }
  static float down(const twill::Rect& r) { return (r.y + r.h / 2 + 0.5f) / kHeight; }
  void tap(const twill::Rect& r, SDL_TouchID device = kFront) {
    platform.advance_ms(500);
    finger(SDL_FINGERDOWN, across(r), down(r), device);
    frame();
    finger(SDL_FINGERUP, across(r), down(r), device);
    frame();
  }
};

void test_positions_reach_every_edge() {
  struct {
    float x, y;
    int px, py;
  } const places[] = {
      {0.5f, 0.5f, 480, 272}, {0, 0, 0, 0}, {1, 0, 959, 0}, {0, 1, 0, 543}, {1, 1, 959, 543}, {0.25f, 0.75f, 240, 408},
  };
  twill::FingerInput fingers{kFront};
  for (const auto& at : places) {
    for (const Uint32 type : {SDL_FINGERDOWN, SDL_FINGERMOTION, SDL_FINGERUP}) {
      SDL_Event e{};
      e.type = type;
      e.tfinger.touchId = kFront;
      e.tfinger.x = at.x;
      e.tfinger.y = at.y;
      twill::PointerEvent p;
      CHECK(fingers.take(e, {kWidth, kHeight}, p));
      CHECK(p.x == at.px && p.y == at.py);
      CHECK(p.source == twill::PointerEvent::Touch);
    }
  }
}

void test_rear_touches_do_nothing() {
  Vita vita;
  const twill::Rect mixer = vita.app.tab_rect(twill::App::View::Mixer);
  vita.tap(mixer, kRear);
  CHECK(vita.app.view() == twill::App::View::Arrangement);

  vita.finger(SDL_FINGERDOWN, 0.5f, 0.5f, kRear, 0);
  vita.frame();
  vita.tap(mixer);
  CHECK(vita.app.view() == twill::App::View::Mixer);
  vita.finger(SDL_FINGERUP, 0.5f, 0.5f, kRear, 0);
  vita.frame();
}

void test_one_tap_is_one_action() {
  Vita vita;
  vita.app.show(twill::App::View::Mixer);
  vita.frame();
  const twill::Rect mute = vita.app.mixer().cell_rect(0, twill::MixerView::kMuteRow);
  vita.tap(mute);
  vita.made_up_mouse(SDL_MOUSEBUTTONDOWN, mute);
  vita.frame();
  vita.made_up_mouse(SDL_MOUSEBUTTONUP, mute);
  vita.frame();
  CHECK(vita.app.project().tracks[0].mute);
}

void test_touch_and_buttons_share_the_selection() {
  Vita vita;
  vita.tap(vita.app.arrangement().header_rect(2));
  CHECK(vita.app.track() == 2);
  vita.press(twill::kDown);
  CHECK(vita.app.track() == 3);
  vita.tap(vita.app.arrangement().header_rect(1));
  CHECK(vita.app.track() == 1);
}

void test_suspend_is_not_a_tap() {
  for (const bool suspended : {false, true}) {
    Vita vita;
    const twill::Rect bar = vita.app.arrangement().bar_rect(1, 5);
    const auto& clips = vita.app.project().tracks[1].arrangement;
    vita.app.history().set_arrangement(1, {});
    vita.frame();
    vita.finger(SDL_FINGERDOWN, Vita::across(bar), Vita::down(bar));
    vita.frame();
    if (suspended) vita.fingers.cancel(vita.platform.pointer);
    else vita.finger(SDL_FINGERUP, Vita::across(bar), Vita::down(bar));
    vita.frame();
    CHECK(clips.size() == (suspended ? 0u : 1u));
  }
}

void test_suspend_lets_go_of_everything() {
  {
    Vita vita;
    const twill::ArrangementView& arrangement = vita.app.arrangement();
    vita.finger(SDL_FINGERDOWN, 0.7f, 0.5f, kFront, 0);
    vita.finger(SDL_FINGERDOWN, 0.9f, 0.5f, kFront, 1);
    vita.frame();
    vita.finger(SDL_FINGERMOTION, 0.4f, 0.5f, kFront, 0);
    vita.finger(SDL_FINGERMOTION, 0.6f, 0.5f, kFront, 1);
    vita.frame();
    CHECK(arrangement.scroll_bar() == 3);
    CHECK(arrangement.bars_per_cell() == 1);
    vita.fingers.cancel(vita.platform.pointer);
    vita.frame();
    vita.tap(vita.app.tab_rect(twill::App::View::Mixer));
    CHECK(vita.app.view() == twill::App::View::Mixer);
  }
  Vita vita;
  vita.app.show(twill::App::View::PianoRoll);
  vita.frame();
  const twill::Rect keys = vita.app.roll().keys_rect();
  const float x = Vita::across(keys), y = Vita::down(keys);
  vita.finger(SDL_FINGERDOWN, x, y);
  vita.frame();
  vita.finger(SDL_FINGERMOTION, x, y + 0.1f);
  vita.frame();
  CHECK(vita.app.roll().key_held() >= 0);

  vita.fingers.cancel(vita.platform.pointer);
  vita.frame();
  CHECK(vita.app.roll().key_held() == -1);

  vita.finger(SDL_FINGERMOTION, x, y + 0.2f);
  vita.frame();
  vita.finger(SDL_FINGERUP, x, y + 0.2f);
  vita.frame();
  CHECK(vita.app.roll().key_held() == -1);
  vita.tap(vita.app.tab_rect(twill::App::View::Mixer));
  CHECK(vita.app.view() == twill::App::View::Mixer);
}

}  // namespace

int main(int, char**) {
  struct {
    const char* name;
    void (*run)();
  } const tests[] = {
      {"positions_reach_every_edge", test_positions_reach_every_edge},
      {"rear_touches_do_nothing", test_rear_touches_do_nothing},
      {"one_tap_is_one_action", test_one_tap_is_one_action},
      {"touch_and_buttons_share_the_selection", test_touch_and_buttons_share_the_selection},
      {"suspend_is_not_a_tap", test_suspend_is_not_a_tap},
      {"suspend_lets_go_of_everything", test_suspend_lets_go_of_everything},
  };
  for (const auto& test : tests) {
    const int before = failures;
    test.run();
    std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", test.name);
  }
  return failures ? 1 : 0;
}
