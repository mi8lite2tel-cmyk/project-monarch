// The keyboard of the app, for programs in which the player has to type. Android's own keyboards
// expect a text field of Android, and a password should not pass through another app.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../bridge/x11/server.h"

namespace monarch_app {

// How the picture of the program, the keyboard and black bars share the screen. The unit is a
// pixel of the picture; Android scales the whole to the screen.
struct Arrangement {
  int width, height;  // of the whole
  int x, y;           // where the picture starts
  int keyboard;       // its height, at the lower edge; 0: closed
};
Arrangement arrange(int pictureWidth, int pictureHeight, int screenWidth, int screenHeight, bool keyboard);

struct Key {
  int code;  // of linux/input-event-codes.h; 0 closes the keyboard, -1 offers to send the log
  float x, y, width, height;  // parts of the keyboard
};
// Reads what keyboard.py wrote beside the picture of the keys.
bool readKeys(const std::string& text, std::vector<Key>&);

class Keyboard {
 public:
  explicit Keyboard(std::function<void(const monarch_x11::Input&)> send) : send_(std::move(send)) {}
  void set(std::vector<Key> keys) { keys_ = std::move(keys); }
  // Places are parts of the keyboard, from 0 to 1.
  void down(int finger, float x, float y);
  // False: this finger is not on the keyboard.
  bool up(int finger);
  bool takeClosed() { return std::exchange(closed_, false); }
  bool takeLogWanted() { return std::exchange(logWanted_, false); }
  bool shifted() const { return shift_ != Shift::Off; }
  std::vector<Key> pressed() const;

 private:
  enum class Shift { Off, Once, Locked };
  void send(int code, bool down) { send_({monarch_x11::Input::Key, 0, 0, code, down}); }
  std::function<void(const monarch_x11::Input&)> send_;
  std::vector<Key> keys_;
  std::map<int, int> fingers_;  // which key each holds, -1: none
  Shift shift_ = Shift::Off;
  bool closed_ = false, logWanted_ = false;
};

}  // namespace monarch_app
