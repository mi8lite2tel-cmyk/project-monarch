// A small X server inside monarch-run. A phone has no X11, but Linux games draw
// their windows with it, so the game talks to this one over an ordinary X11
// connection. Its own libX11 or libxcb stays as it is.
#pragma once
#include <chrono>
#include <cstdint>
#include <memory>

namespace monarch_x11 {

// Where the windows go: the surface of an Android app, or a file in a test.
class Screen {
 public:
  virtual ~Screen() = default;
  // One finished picture of the main window, 0x00RRGGBB, `stride` pixels to a line.
  // It is never larger than the screen. Called by the thread of the server.
  virtual void show(const uint32_t* pixels, int width, int height, int stride) = 0;

  // What Vulkan draws into. Android takes it away while the app is hidden and gives
  // another one afterwards, so every window has a number.
  struct Native {
    void* window = nullptr;  // an ANativeWindow that the caller has to release; null in a test
    uint32_t number = 0;     // 0: there is none
  };
  virtual uint32_t nativeNumber() = 0;
  // Waits until there is one, but not longer than this.
  virtual Native nativeWindow(std::chrono::nanoseconds longest) = 0;
  virtual void nativeSize(int& width, int& height) { width = height = 0; }
};

struct Input {
  enum Kind { Motion, Place, Move, Button, Key, Close, Next } kind;  // Next: the lowest window comes to the top
  int x = 0, y = 0;   // Motion, Place: where in the main window; Move: how far
  int code = 0;       // Button: 1 left, 2 middle, 3 right, 4 and 5 wheel; Key: number from linux/input-event-codes.h
  bool down = false;
};

// Memory that the program shares with the server, by the number that shmget() gave.
using FindMemory = std::shared_ptr<uint8_t> (*)(int id, size_t& size);
// Starts the server and its thread. The screen has to stay. Without the last argument
// every picture goes through the connection.
void start(Screen&, int width, int height, FindMemory = nullptr);
// The other end of a new connection, or -1. Does what connect() to an X server would.
int connect();
// Takes the connections of other processes from this listening socket, in a thread of its own.
void accept(int socket, FindMemory = nullptr);
void send(const Input&);
// The size of a window; false: there is none with this number.
bool windowSize(uint32_t window, int& width, int& height);
Screen& screen();
// The size of the picture: that of the main window, or of the whole screen without one.
void pictureSize(int& width, int& height);
// The program holds the pointer and puts it back after every movement, as 3D games do to
// turn the camera. Then only the way of a Motion counts, and Place, which is where a
// finger came down, moves nothing.
bool looksAround();
// Shows the last picture again, for example because the surface of the app is a new one.
void refresh();

// For tests, "1280x720:<directory>": the screen is the file `screen` there, and
// the pipe `input` takes lines like "motion 640 360", "place 640 360", "move -5 0", "button 1 1", "key 30 0", "close 0 0".
// "pad 304 1" is for the gamepad (bridge/gamepad): a code and its value.
// "background 1 0" takes the window of Vulkan away and "background 0 0" gives a new one.
void startInDirectory(const char* setting, FindMemory = nullptr);

}  // namespace monarch_x11
