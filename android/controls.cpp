#include "controls.h"

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace monarch_app {

using monarch_x11::Input;

std::vector<Control> readControls(const std::string& text, const std::string& program) {
  std::map<std::string, std::vector<Control>> all;
  std::istringstream lines(text);
  std::string of;
  int words = 0;
  for (std::string line; std::getline(lines, line);) {
    std::istringstream in(line);
    std::string what, word, code;
    in >> what;
    Control c{0, 0, 0, 0, -1};
    if (what == "game") of = line.size() > 5 ? line.substr(5) : "";
    if (what == "button") {
      in >> word >> code;
      c.word = words++;
      c.code = code[0] == 'm' ? -atoi(code.c_str() + 1) : atoi(code.c_str());
    }
    if ((what == "button" || what == "stick") && in >> c.x >> c.y >> c.radius) all[of].push_back(c);
  }
  std::string game;
  for (auto& [name, controls] : all) if (!name.empty() && program.find("/common/" + name + "/") != program.npos) game = name;
  auto& those = all[game];
  if (!those.empty()) those.push_back({kSwitch, 0.07f, 0.17f, 0.045f, -1});
  return those;
}

const Control* Controls::stick() const {
  for (auto& c : all_) if (!c.code) return &c;
  return nullptr;
}

bool Controls::holds(int control) const {
  return std::any_of(fingers_.begin(), fingers_.end(), [&](auto& f) { return f.second.control == control; });
}

void Controls::emit(int code, bool down) {
  if (code < 0) send_({Input::Button, 0, 0, -code, down});
  else send_({Input::Key, 0, 0, code, down});
}

void Controls::press(int code, int64_t now) {
  if (ending_.erase(code)) emit(code, false), held_.erase(code);
  if (held_.emplace(code, now).second) emit(code, true);
}

void Controls::release(int code, int64_t now) {
  const auto h = held_.find(code);
  if (h == held_.end()) return;
  if (now - h->second < kPress) { ending_[code] = h->second + kPress; return; }
  emit(code, false);
  held_.erase(h);
  ending_.erase(code);
}

void Controls::walk(int64_t now) {
  // Eight directions: a side counts from 22.5 degrees on.
  const float far = std::hypot(knobX_, knobY_), side = far * 0.383f;
  const bool walks = far > 0.25f;
  const struct { int code; bool on; } keys[] = {{KEY_W, knobY_ < -side}, {KEY_S, knobY_ > side}, {KEY_A, knobX_ < -side}, {KEY_D, knobX_ > side}};
  for (auto& k : keys) {
    if (!(walks && k.on)) release(k.code, now);
    else if (!held_.count(k.code) || ending_.count(k.code)) press(k.code, now);
  }
}

bool Controls::down(int finger, float x, float y, int64_t now) {
  const Control* s = stick();
  for (size_t i = 0; i < all_.size(); i++) {
    const Control& c = all_[i];
    if (c.code != kSwitch && (!open_ || !c.code)) continue;
    if (std::hypot(x - this->x(c), y - Controls::y(c)) > c.radius * 1.15f) continue;
    fingers_[finger] = {int(i), x, y, 0, 0, false, x, y};
    if (c.code == kSwitch) {
      open_ = !open_;
      if (!open_) letGo(now);
    } else {
      press(c.code, now);
    }
    return true;
  }
  if (open_ && s && !walking_) {
    // While the mouse is the camera, the stick comes to the finger.
    const float r = s->radius, homeX = this->x(*s), homeY = Controls::y(*s);
    const bool near = std::hypot(x - homeX, y - homeY) < r * 1.2f;
    if (near || (looks_ && x < wide_ * 0.4f && y > 0.35f)) {
      stickX_ = near ? homeX : std::max(x, r), stickY_ = near ? homeY : std::min(y, 1 - r);
      walking_ = true;
      fingers_[finger] = {int(s - all_.data()), x, y, 0, 0, false, x, y};
      move(finger, x, y, 0, now);
      return true;
    }
  }
  if (!looks_) return false;
  fingers_[finger] = {-1, x, y, 0, 0, true, x, y};
  return true;
}

bool Controls::move(int finger, float x, float y, float perHeight, int64_t now) {
  const auto at = fingers_.find(finger);
  if (at == fingers_.end()) return false;
  Finger& f = at->second;
  if (f.control >= 0 && !all_[size_t(f.control)].code) {
    const float r = all_[size_t(f.control)].radius, byX = (x - stickX_) / r, byY = (y - stickY_) / r, far = std::max(1.f, std::hypot(byX, byY));
    knobX_ = byX / far, knobY_ = byY / far;
    walk(now);
    return true;
  }
  if (!f.turns && std::hypot(x - f.fromX, y - f.fromY) > 0.02f) f.turns = true;  // a finger on a button never rests quite
  if (f.turns && looks_ && !(f.control >= 0 && all_[size_t(f.control)].code == kSwitch)) {
    f.restX += (x - f.x) * perHeight, f.restY += (y - f.y) * perHeight;
    const int byX = int(std::lround(f.restX)), byY = int(std::lround(f.restY));
    f.restX -= float(byX), f.restY -= float(byY);
    if (byX || byY) send_({Input::Move, byX, byY});
  }
  f.x = x, f.y = y;
  return true;
}

bool Controls::up(int finger, int64_t now) {
  const auto at = fingers_.find(finger);
  if (at == fingers_.end()) return false;
  const int control = at->second.control;
  fingers_.erase(at);
  if (control < 0) return true;
  const int code = all_[size_t(control)].code;
  if (!code) walking_ = false, knobX_ = knobY_ = 0, walk(now);
  else if (code != kSwitch && !holds(control)) release(code, now);
  return true;
}

void Controls::letGo(int64_t now) {
  walking_ = false;
  knobX_ = knobY_ = 0;
  for (auto& [finger, f] : fingers_) f.control = -1;
  for (auto all = held_; auto& [code, since] : all) release(code, now);
}

void Controls::cancel(int64_t now) {
  letGo(now);
  fingers_.clear();
}

void Controls::look(bool looks, int64_t now) {
  if (looks) {
    gone_ = -1;
    if (!looks_) looks_ = open_ = true;
  } else if (looks_) {
    if (gone_ < 0) gone_ = now;
    if (now - gone_ < kGone) return;
    looks_ = open_ = false;
    letGo(now);
  }
}

void Controls::tick(int64_t now) {
  for (auto all = ending_; auto& [code, when] : all) if (now >= when) release(code, now);
}

int64_t Controls::next() const {
  int64_t first = -1;
  for (auto& [code, when] : ending_) if (first < 0 || when < first) first = when;
  return first;
}

Controls::Shown Controls::shown() const {
  Shown s;
  s.open = open_;
  const Control* home = stick();
  if (home) s.stickX = walking_ ? stickX_ : x(*home), s.stickY = walking_ ? stickY_ : y(*home);
  s.knobX = knobX_, s.knobY = knobY_;
  for (size_t i = 0; i < all_.size(); i++) if (all_[i].code && all_[i].code != kSwitch && holds(int(i))) s.pressed.push_back(int(i));
  return s;
}

// ---- pictures

namespace {

constexpr int kWordWidth = 128, kWordHeight = 64;  // see controls.py

struct Color { float r, g, b; };
constexpr Color kGround{14, 15, 18}, kSign{236, 231, 218}, kHeld{184, 137, 43};

// Lays a colour over what is there.
void lay(uint32_t& to, Color c, float part) {
  if (part <= 0) return;
  part = std::min(part, 1.f);
  const float rest = 1 - part;
  auto one = [&](int shift, float v) { return uint32_t(std::lround(float(to >> shift & 255) * rest + v * part)) << shift; };
  to = one(0, c.r) | one(8, c.g) | one(16, c.b) | one(24, 255);
}

}  // namespace

void drawControls(const Controls& controls, const Controls::Shown& shown, const std::string& words, uint32_t* pixels, int width, int height, int stride, int left, int top, int screenHeight) {
  for (int y = 0; y < height; y++) memset(pixels + size_t(y) * size_t(stride), 0, size_t(width) * 4);
  const float unit = float(screenHeight);
  for (size_t i = 0; i < controls.all().size(); i++) {
    const Control& c = controls.all()[i];
    if (!shown.open && c.code != kSwitch) continue;
    const bool isStick = !c.code, held = std::find(shown.pressed.begin(), shown.pressed.end(), int(i)) != shown.pressed.end();
    const float atX = (isStick ? shown.stickX : controls.x(c)) * unit - float(left), atY = (isStick ? shown.stickY : Controls::y(c)) * unit - float(top), r = c.radius * unit, line = std::max(1.5f, unit * 0.004f);
    for (int y = std::max(0, int(atY - r - 2)); y < std::min(height, int(atY + r + 3)); y++)
      for (int x = std::max(0, int(atX - r - 2)); x < std::min(width, int(atX + r + 3)); x++) {
        uint32_t& to = pixels[size_t(y) * size_t(stride) + size_t(x)];
        const float byX = float(x) + 0.5f - atX, byY = float(y) + 0.5f - atY, inside = r - std::hypot(byX, byY);
        lay(to, held ? kHeld : kGround, std::clamp(inside + 0.5f, 0.f, 1.f) * (isStick ? 0.22f : held ? 0.75f : 0.4f));
        lay(to, kSign, std::clamp(std::min(inside + 0.5f, line - inside + 0.5f), 0.f, 1.f) * 0.55f);
        if (c.code == kSwitch) {  // a cross and two points, as on a gamepad
          const float u = byX / r, v = byY / r;
          const bool cross = (std::abs(u + 0.32f) < 0.28f && std::abs(v) < 0.1f) || (std::abs(u + 0.32f) < 0.1f && std::abs(v) < 0.28f);
          const bool points = std::hypot(u - 0.22f, v - 0.14f) < 0.12f || std::hypot(u - 0.52f, v + 0.14f) < 0.12f;
          if (cross || points) lay(to, kSign, shown.open ? 0.9f : 0.6f);
        }
        if (c.word < 0) continue;
        const float scale = 1.7f * r / kWordWidth, u = byX / scale + kWordWidth / 2.f - 0.5f, v = byY / scale + kWordHeight / 2.f - 0.5f;
        if (u < 0 || v < 0 || u >= kWordWidth - 1 || v >= kWordHeight - 1) continue;
        const size_t place = (size_t(c.word) * kWordHeight + size_t(v)) * kWordWidth + size_t(u);
        if (place + kWordWidth + 1 >= words.size()) continue;
        auto p = [&](size_t n) { return float(uint8_t(words[place + n])); };
        const float right = u - std::floor(u), down = v - std::floor(v);
        lay(to, kSign, ((p(0) * (1 - right) + p(1) * right) * (1 - down) + (p(kWordWidth) * (1 - right) + p(kWordWidth + 1) * right) * down) / 255 * 0.95f);
      }
  }
}

void drawKnob(uint32_t* pixels, int size, int stride) {
  const float r = float(size) / 2;
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      uint32_t& to = pixels[size_t(y) * size_t(stride) + size_t(x)] = 0;
      lay(to, kSign, std::clamp(r - 0.5f - std::hypot(float(x) + 0.5f - r, float(y) + 0.5f - r), 0.f, 1.f) * 0.6f);
    }
}

}  // namespace monarch_app
