// A gamepad for the program. A phone does not let an app read /dev/input, so the
// program finds a device file there that only this process has: an Xbox 360 controller,
// which every Linux game knows. What it does comes from the app or from a test.
#pragma once
#include <linux/input-event-codes.h>

namespace monarch_gamepad {

constexpr char kPath[] = "/dev/input/event31";  // far from the numbers that Linux gives out

// From now on the program finds it. Has to be told where to look as well:
// SDL does what SDL_JOYSTICK_DEVICE says.
void plugIn();

// Codes of linux/input-event-codes.h: BTN_A and so on with 0 or 1, ABS_X, ABS_Y, ABS_RX
// and ABS_RY from -32768 to 32767, the triggers ABS_Z and ABS_RZ from 0 to 255, ABS_HAT0X
// and ABS_HAT0Y from -1 to 1. Others are ignored.
struct Change { int code, value; };
void send(const Change* changes, int count);  // at the same moment
template <int n> void send(const Change (&changes)[n]) { send(changes, n); }

}  // namespace monarch_gamepad
