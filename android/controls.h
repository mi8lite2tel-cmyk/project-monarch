// Controls on the glass: a stick for walking and buttons, for games that want a keyboard and turn the camera with
// the mouse. Everywhere else on the screen a finger turns the camera, also one that has come down on a button.
// Places are in parts of the height of the screen, so that the controls have the same size on every phone.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "../bridge/x11/server.h"

namespace monarch_app {

struct Control {
  int code;                // of linux/input-event-codes.h, or -1 to -3 for the buttons of the mouse; 0: the stick, kSwitch: shows and hides the others
  float x, y, radius;      // negative: from the right or lower edge
  int word;                // which picture of controls.py, -1: none
};
constexpr int kSwitch = 1000;
// Those for the game with this program, or for all others.
std::vector<Control> readControls(const std::string& text, const std::string& program);

class Controls {
 public:
  explicit Controls(std::function<void(const monarch_x11::Input&)> send) : send_(std::move(send)) {}
  void set(std::vector<Control> all) { all_ = std::move(all); }
  bool any() const { return !all_.empty(); }
  void size(float width, float height) { wide_ = width / height; }  // of the screen

  // False: the finger is not for the controls. `looks`: the mouse turns the camera at the moment.
  bool down(int finger, float x, float y, int64_t now);
  // `perHeight`: how many pixels of the game the height of the screen has.
  bool move(int finger, float x, float y, float perHeight, int64_t now);
  bool up(int finger, int64_t now);
  void cancel(int64_t now);
  // Has to be called often: the game decides when it holds the mouse. Times are in milliseconds.
  void look(bool looks, int64_t now);
  // Has to be called at the time that next() returns; -1: not needed.
  void tick(int64_t now);
  int64_t next() const;

  // What the screen shows.
  struct Shown {
    bool open = false;
    float stickX = 0, stickY = 0, knobX = 0, knobY = 0;  // the knob: from the middle of the stick
    std::vector<int> pressed;                            // indices of all()
    bool operator==(const Shown&) const = default;
  };
  Shown shown() const;
  const std::vector<Control>& all() const { return all_; }
  float x(const Control& c) const { return c.x < 0 ? wide_ + c.x : c.x; }
  static float y(const Control& c) { return c.y < 0 ? 1 + c.y : c.y; }

 private:
  static constexpr int64_t kPress = 60;    // games that only look once per picture have to see a press
  static constexpr int64_t kGone = 300;    // the game lets go of the mouse for a moment at times
  struct Finger {
    int control;       // index, -1: only turns the camera
    float x, y;        // where it was
    float restX = 0, restY = 0;  // of pixels
    bool turns = false;
    float fromX = 0, fromY = 0;
  };
  const Control* stick() const;
  bool holds(int control) const;
  void press(int code, int64_t now);
  void release(int code, int64_t now);
  void emit(int code, bool down);
  void walk(int64_t now);
  void letGo(int64_t now);

  std::function<void(const monarch_x11::Input&)> send_;
  std::vector<Control> all_;
  float wide_ = 2;
  std::map<int, Finger> fingers_;
  std::map<int, int64_t> held_, ending_;  // codes: since when, and when they are due to end
  bool looks_ = false, open_ = false;
  int64_t gone_ = -1;                     // since when the game has not held the mouse
  float stickX_ = 0, stickY_ = 0, knobX_ = 0, knobY_ = 0;
  bool walking_ = false;
};

// Draws what does not move into a part of the screen: `height` is that of the whole screen in pixels, and the part
// begins at left and top. Pixels are premultiplied, red comes first. `words` is what controls.py makes.
void drawControls(const Controls&, const Controls::Shown&, const std::string& words, uint32_t* pixels, int width, int height, int stride, int left, int top, int screenHeight);
void drawKnob(uint32_t* pixels, int size, int stride);

}  // namespace monarch_app
