#include "app/InputTracker.h"

#include <cctype>

#include "gfx/Font.h"

namespace twill {

const char* button_name(Button b) {
  switch (b) {
    case kUp: return "Up";
    case kDown: return "Down";
    case kLeft: return "Left";
    case kRight: return "Right";
#ifdef __vita__
    case kA: return "Cross";
    case kB: return "Circle";
    case kX: return "Square";
    case kY: return "Triangle";
#else
    case kA: return "A";
    case kB: return "B";
    case kX: return "X";
    case kY: return "Y";
#endif
    case kL: return "L";
    case kR: return "R";
    case kL2: return "L2";
    case kR2: return "R2";
    case kStart: return "Start";
    case kSelect: return "Select";
    case kMenu: return "Menu";
  }
  return "?";
}

std::string button_labels(std::string_view text) {
#ifdef __vita__
  std::string out;
  const auto word_char = [](unsigned char ch) { return std::isalnum(ch) != 0; };
  for (size_t start = 0; start < text.size();) {
    if (!word_char(text[start])) {
      out += text[start++];
      continue;
    }
    size_t end = start + 1;
    while (end < text.size() && word_char(text[end])) ++end;
    const auto word = text.substr(start, end - start);
    if (word == "A") out += char(ButtonIcon::Cross);
    else if (word == "B") out += char(ButtonIcon::Circle);
    else if (word == "X") out += char(ButtonIcon::Square);
    else if (word == "Y") out += char(ButtonIcon::Triangle);
    else if (word == "Up") out += char(ButtonIcon::Up);
    else if (word == "Down") out += char(ButtonIcon::Down);
    else if (word == "Left") out += char(ButtonIcon::Left);
    else if (word == "Right") out += char(ButtonIcon::Right);
    else if (word == "D" && text.substr(end, 4) == "-pad") {
      out += char(ButtonIcon::DPad);
      end += 4;
    }
    else if (word == "L1") out += button_name(kL);
    else if (word == "R1") out += button_name(kR);
    else if (word == "Sel") out += button_name(kSelect);
    else out += word;
    start = end;
  }
  return out;
#else
  return std::string(text);
#endif
}

void InputTracker::update(uint32_t raw, uint64_t now) {
  if (raw & kModifiers) chorded_ |= raw & ~raw_ & ~kModifiers;
  const uint32_t held = (raw & kModifiers) ? raw : raw & ~chorded_;
  pressed_ = held & ~held_;
  released_ = held_ & ~held & ~chorded_;
  chorded_ &= raw;
  raw_ = raw;
  held_ = held;
  repeat_ = 0;
  for (int i = 0; i < kNumButtons; ++i) {
    uint32_t bit = 1u << i;
    if (!(bit & kRepeatable)) continue;
    if (pressed_ & bit) {
      next_repeat_[i] = now + kRepeatDelayUs;
    } else if ((held_ & bit) && now >= next_repeat_[i]) {
      repeat_ |= bit;
      next_repeat_[i] = now + kRepeatIntervalUs;
    }
  }
}

}  // namespace twill
