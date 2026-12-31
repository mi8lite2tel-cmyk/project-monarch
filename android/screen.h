// The screen of the phone: the picture of the program, and the keyboard below it if the player types.
#pragma once
#include <android/native_window.h>

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "../bridge/x11/server.h"
#include "keyboard.h"

namespace monarch_app {

class Surface final : public monarch_x11::Screen {
 public:
  void set(ANativeWindow*);  // null: Android has taken it away
  // Waits for the first window: Android makes it when the app becomes visible.
  void size(int& width, int& height);
  void show(const uint32_t* pixels, int width, int height, int stride) override;
  uint32_t nativeNumber() override;
  Native nativeWindow(std::chrono::nanoseconds longest) override;
  void nativeSize(int& width, int& height) override;

  // The size that places of fingers refer to. A window whose buffers have a size of their own only tells that one.
  void measured(int width, int height);
  // From now on there is a button that opens the keyboard. `pictures` is what keyboard.py makes.
  void offerKeyboard(std::string pictures);
  void showKeys(bool open, bool shifted, std::vector<Key> pressed);

  struct Place {
    enum { Picture, Button, Keys } on;
    int x, y;          // in the picture
    float keyX, keyY;  // parts of the keyboard
  };
  Place place(float x, float y);

 private:
  Arrangement arrangement(int width, int height) const { return arrange(width, height, screenWidth_, screenHeight_, open_); }
  int buttonSize(const Arrangement& a) const { return a.height / 11; }
  void drawKeys(int width, int height);
  static void drawButton(ANativeWindow_Buffer&, int x, int y, int size);

  std::mutex busy_;  // guards everything
  std::condition_variable arrived_;
  ANativeWindow* window_ = nullptr;
  uint32_t windows_ = 0;  // so far
  bool forVulkan_ = false;
  bool drawn_ = false;  // into window_, by show()
  int screenWidth_ = 1, screenHeight_ = 1;
  std::string pictures_;  // of the keys
  bool open_ = false, shifted_ = false;
  std::vector<Key> pressed_;
  std::vector<uint32_t> keys_;  // drawn in the colours of the window
  int keysWidth_ = 0;           // 0: they have to be drawn again
};

}  // namespace monarch_app
