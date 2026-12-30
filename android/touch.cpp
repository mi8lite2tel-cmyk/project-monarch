#include "touch.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

Touch::Point Touch::middle() const {
  Point p{0, 0};
  for (auto& [id, f] : fingers_) p.x += f.x, p.y += f.y;
  const int n = std::max<int>(1, int(fingers_.size()));
  return {p.x / n, p.y / n};
}

double Touch::spread() const {
  if (fingers_.size() < 2) return 1;
  auto &a = fingers_.begin()->second, &b = std::next(fingers_.begin())->second;
  return std::max(1.0, std::hypot(a.x - b.x, a.y - b.y));
}

void Touch::press(int code, int64_t now) {
  if (held_) button(held_, false);  // still held from the last tap
  held_ = code;
  pressed_ = now;
  releaseAt_ = -1;
  button(code, true);
}

void Touch::release(int64_t now) {
  if (!held_) return;
  if (now - pressed_ < kPress) { releaseAt_ = pressed_ + kPress; return; }
  button(held_, false);
  held_ = 0;
  releaseAt_ = -1;
}

void Touch::down(int finger, int x, int y, int64_t now) {
  if (is_ == Is::Over && !fingers_.empty()) { fingers_[finger] = {x, y}; return; }
  if (releaseAt_ >= 0) { button(held_, false); held_ = 0; releaseAt_ = -1; }  // before the pointer goes elsewhere
  fingers_[finger] = {x, y};
  since_ = now;
  if (fingers_.size() == 1) {
    is_ = Is::Undecided;
    start_ = {x, y};
    place(start_);
  } else if (fingers_.size() == 2 && is_ == Is::Undecided) {
    is_ = Is::TwoUndecided;
    start_ = middle();
    startSpread_ = spread();
    place(start_);
  } else {
    release(now);
    is_ = Is::Over;
  }
}

void Touch::move(int finger, int x, int y, int64_t now) {
  auto f = fingers_.find(finger);
  if (f == fingers_.end()) return;
  f->second = {x, y};
  changed(now);
}

void Touch::changed(int64_t now) {
  const Point p = middle();
  const bool moved = std::hypot(p.x - start_.x, p.y - start_.y) > slop_;
  switch (is_) {
    case Is::Undecided:
      if (!moved) return;
      if (pages_) { is_ = Is::Scrolling; return changed(now); }
      if (!looksAround_()) press(1, now);  // where the finger came down
      is_ = Is::Dragging;
      [[fallthrough]];
    case Is::Dragging: pointer(p); return;
    case Is::Scrolling:  // the pointer stays: it says which page
      for (; p.y - start_.y >= kPage; start_.y += kPage) turn(4);
      for (; start_.y - p.y >= kPage; start_.y -= kPage) turn(5);
      for (; p.x - start_.x >= kPage; start_.x += kPage) turn(6);
      for (; start_.x - p.x >= kPage; start_.x -= kPage) turn(7);
      return;
    case Is::TwoUndecided:
      if (std::abs(spread() - startSpread_) > 3 * slop_) { is_ = Is::Pinching; return changed(now); }
      if (!moved) return;
      press(3, now);
      is_ = Is::TwoDragging;
      [[fallthrough]];
    case Is::TwoDragging: pointer(p); return;
    case Is::Pinching:
      for (constexpr double kStep = 1.25;;) {
        const double by = spread() / startSpread_;
        if (by < kStep && by > 1 / kStep) return;
        turn(by > 1 ? 4 : 5);
        startSpread_ *= by > 1 ? kStep : 1 / kStep;
      }
    case Is::Free: case Is::Over: return;
  }
}

void Touch::up(int finger, int64_t now) {
  if (!fingers_.erase(finger)) return;
  if (is_ == Is::Undecided) press(1, now);
  if (is_ == Is::TwoUndecided) press(3, now);
  release(now);
  is_ = fingers_.empty() ? Is::Free : Is::Over;
}

void Touch::cancel(int64_t now) {
  fingers_.clear();
  release(now);
  is_ = Is::Free;
}

void Touch::tick(int64_t now) {
  if (releaseAt_ >= 0 && now >= releaseAt_) release(now);
  if (is_ == Is::Undecided && !pages_ && now >= since_ + kDecide) { press(1, now); is_ = Is::Dragging; }
}

int64_t Touch::next() const {
  int64_t t = releaseAt_;
  if (is_ == Is::Undecided && !pages_) t = t < 0 ? since_ + kDecide : std::min(t, since_ + kDecide);
  return t;
}
