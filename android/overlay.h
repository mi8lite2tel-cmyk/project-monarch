// Pictures over the one of the game. Vulkan owns the window of the game, so the controls are surfaces of
// their own, which Android puts on top. The game does not know of them. Main thread only.
#pragma once
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <android/surface_control.h>

#include <string>

#include "controls.h"

namespace monarch_app {

class Overlay {
 public:
  void setWords(std::string words) { words_ = std::move(words); }  // what controls.py makes
  void set(ANativeWindow*);  // null: Android has taken it away
  void show(const Controls&, int screenWidth, int screenHeight);

 private:
  struct Layer {
    ASurfaceControl* control = nullptr;
    AHardwareBuffer* buffers[3] = {};  // one is on the screen, one on its way there
    int width = 0, height = 0, next = 0;
    // Null if there is no memory.
    uint32_t* begin(int width, int height, int& stride);
    void end(ASurfaceTransaction*);
    void drop();
  };
  Layer still_, knob_;
  std::string words_;
  Controls::Shown last_;
  int lastWidth_ = 0, lastHeight_ = 0;  // 0: nothing is there yet
};

}  // namespace monarch_app
