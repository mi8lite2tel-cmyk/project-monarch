#include "keyboard.h"

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>

namespace monarch_app {

Arrangement arrange(int pictureWidth, int pictureHeight, int screenWidth, int screenHeight, bool keyboard) {
  Arrangement a{pictureWidth, pictureHeight, 0, 0, 0};
  if (keyboard) a.keyboard = pictureHeight * 3 / 4;
  a.height += a.keyboard;
  const int64_t wide = int64_t(a.width) * screenHeight, high = int64_t(a.height) * screenWidth;
  if (std::abs(wide - high) * 100 > high) {  // otherwise nobody sees the difference
    if (wide < high) a.width = int(high / screenHeight);
    else a.height = int(wide / screenWidth);
  }
  a.x = (a.width - pictureWidth) / 2;
  a.y = (a.height - a.keyboard - pictureHeight) / 2;
  return a;
}

bool readKeys(const std::string& text, std::vector<Key>& keys) {
  std::istringstream in(text);
  std::string word;
  float columns, rows;
  if (!(in >> word >> columns >> rows) || word != "cells") return false;
  for (Key k; in >> k.code >> k.x >> k.y >> k.width >> k.height;) keys.push_back({k.code, k.x / columns, k.y / rows, k.width / columns, k.height / rows});
  return in.eof() && !keys.empty();
}

void Keyboard::down(int finger, float x, float y) {
  int which = -1;
  for (size_t i = 0; i < keys_.size(); i++) {
    const Key& k = keys_[i];
    if (x >= k.x && x < k.x + k.width && y >= k.y && y < k.y + k.height) which = int(i);
  }
  fingers_[finger] = which;
  if (which < 0) return;
  const int code = keys_[size_t(which)].code;
  if (code <= 0) { (code ? logWanted_ : closed_) = true; return; }
  if (code == KEY_LEFTSHIFT) {  // one tap for one letter, two for more of them
    if (shift_ == Shift::Off) send(code, true);
    if (shift_ == Shift::Locked) send(code, false);
    shift_ = shift_ == Shift::Off ? Shift::Once : shift_ == Shift::Once ? Shift::Locked : Shift::Off;
    return;
  }
  send(code, true);
  if (shift_ == Shift::Once) send(KEY_LEFTSHIFT, false), shift_ = Shift::Off;
}

bool Keyboard::up(int finger) {
  auto f = fingers_.find(finger);
  if (f == fingers_.end()) return false;
  const int code = f->second < 0 ? 0 : keys_[size_t(f->second)].code;
  if (code > 0 && code != KEY_LEFTSHIFT) send(code, false);
  fingers_.erase(f);
  return true;
}

std::vector<Key> Keyboard::pressed() const {
  std::vector<Key> all;
  for (auto& [finger, key] : fingers_) if (key >= 0) all.push_back(keys_[size_t(key)]);
  if (shifted()) for (auto& k : keys_) if (k.code == KEY_LEFTSHIFT) all.push_back(k);
  return all;
}

}  // namespace monarch_app
