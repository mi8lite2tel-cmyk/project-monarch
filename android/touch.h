// Fingers as a mouse, for games that know nothing else:
//   tap                     click
//   one finger moves        drag with the left button; in a 3D game that turns the camera
//                           with the mouse only the movement, and the button if the finger rested first
//   two fingers tap         right click
//   two fingers move        drag with the right button (many games scroll that way)
//   two fingers spread      wheel
// In a program with pages, such as Steam, one finger moves the page under it with the wheel.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "../bridge/x11/server.h"

class Touch {
 public:
  using Send = std::function<void(const monarch_x11::Input&)>;
  // `slop`: how far a finger may slip and still count as resting, in pixels of the game.
  // `looksAround`: whether the game turns its camera with the mouse at the moment.
  Touch(Send send, int slop, std::function<bool()> looksAround) : send_(std::move(send)), slop_(slop), looksAround_(std::move(looksAround)) {}

  void setPages(bool pages) { pages_ = pages; }

  // Times are in milliseconds.
  void down(int finger, int x, int y, int64_t now);
  void move(int finger, int x, int y, int64_t now);
  void up(int finger, int64_t now);
  void cancel(int64_t now);
  // Has to be called at the time that next() returns; -1: not needed.
  void tick(int64_t now);
  int64_t next() const;

 private:
  enum class Is { Free, Undecided, Dragging, Scrolling, TwoUndecided, TwoDragging, Pinching, Over };
  struct Point { int x, y; };
  static constexpr int64_t kDecide = 100;  // a second finger that comes later is another gesture
  static constexpr int kPage = 53;          // pixels that Chromium moves a page with one step of the wheel
  static constexpr int64_t kPress = 60;    // games that only look once per picture have to see a click

  Point middle() const;
  double spread() const;
  void place(Point p) { send_({monarch_x11::Input::Place, p.x, p.y}); }
  void pointer(Point p) { send_({monarch_x11::Input::Motion, p.x, p.y}); }
  void button(int code, bool down) { send_({monarch_x11::Input::Button, 0, 0, code, down}); }
  void press(int code, int64_t now);
  void release(int64_t now);
  void changed(int64_t now);
  void turn(int wheel) { button(wheel, true); button(wheel, false); }

  Send send_;
  int slop_;
  bool pages_ = false;
  std::function<bool()> looksAround_;
  std::map<int, Point> fingers_;
  Is is_ = Is::Free;
  Point start_ = {};
  double startSpread_ = 0;
  int64_t since_ = 0;
  int held_ = 0;              // button, 0: none
  int64_t pressed_ = 0;       // since when
  int64_t releaseAt_ = -1;
};
