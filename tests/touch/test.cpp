// What every gesture has to send to the game.
#include <cstdio>
#include <string>
#include <vector>

#include "../../android/keyboard.h"
#include "../../android/touch.h"

using monarch_x11::Input;

static std::string g_sent;
static int g_failed = 0;

static void send(const Input& i) {
  if (!g_sent.empty()) g_sent += ' ';
  if (i.kind == Input::Motion || i.kind == Input::Place) g_sent += std::to_string(i.x) + "," + std::to_string(i.y);
  else g_sent += (i.down ? "+" : "-") + std::to_string(i.code);
}

static void expect(const char* gesture, const std::string& sent) {
  if (g_sent != sent) printf("%s: sent \"%s\" instead of \"%s\"\n", gesture, g_sent.c_str(), sent.c_str()), g_failed = 1;
  g_sent.clear();
}

// Lets the time pass like the app does.
static void until(Touch& t, int64_t now) {
  for (int64_t n; (n = t.next()) >= 0 && n <= now;) t.tick(n);
}

int main() {
  bool looks = false;
  Touch t(send, 10, [&] { return looks; });

  t.down(0, 100, 50, 0); t.up(0, 30);
  expect("tap: pressed at once", "100,50 +1");
  if (t.next() != 90) printf("tap: released at %lld\n", static_cast<long long>(t.next())), g_failed = 1;
  until(t, 200);
  expect("tap: released later", "-1");

  t.down(0, 100, 50, 1000); t.up(0, 1010); t.down(0, 200, 50, 1040); t.up(0, 1050); until(t, 1300);
  expect("two quick taps", "100,50 +1 -1 200,50 +1 -1");

  t.down(0, 10, 10, 2000); t.move(0, 14, 10, 2010); t.move(0, 40, 10, 2020); t.move(0, 60, 20, 2030); t.up(0, 2200);
  expect("drag", "10,10 +1 40,10 60,20 -1");

  t.down(0, 10, 10, 3000); until(t, 3500); t.move(0, 12, 10, 3510); t.up(0, 3600);
  expect("long press", "10,10 +1 12,10 -1");

  t.down(0, 100, 100, 4000); t.down(1, 200, 100, 4020); t.up(0, 4060); t.up(1, 4070); until(t, 4300);
  expect("tap with two fingers", "100,100 150,100 +3 -3");

  t.down(0, 100, 100, 5000); t.down(1, 200, 100, 5020); until(t, 5150);
  t.move(0, 100, 140, 5160); t.move(1, 200, 140, 5170); t.up(0, 5300); t.move(1, 0, 0, 5310); t.up(1, 5320);
  expect("drag with two fingers", "100,100 150,100 +3 150,120 150,140 -3");

  t.down(0, 100, 100, 6000); t.down(1, 200, 100, 6020); t.move(0, 80, 100, 6100); t.move(1, 220, 100, 6110); t.move(1, 100, 100, 6200); t.up(0, 6300); t.up(1, 6310);
  expect("spread and pinch", "100,100 150,100 +4 -4 +5 -5 +5 -5 +5 -5 +5 -5 +5 -5 +5 -5 +5 -5 +5 -5");

  t.down(0, 5, 5, 7000); t.down(1, 9, 5, 7200); t.up(1, 7300); t.up(0, 7400); until(t, 7600);
  t.down(0, 5, 5, 8000); t.cancel(8010); until(t, 8200);
  g_sent.clear();
  t.down(0, 7, 7, 9000); t.up(0, 9100); until(t, 9300);
  expect("tap after a cancelled one", "7,7 +1 -1");

  looks = true;
  t.down(0, 10, 10, 10000); t.move(0, 40, 10, 10020); t.move(0, 60, 20, 10030); t.up(0, 10200);
  expect("turning the camera", "10,10 40,10 60,20");
  t.down(0, 10, 10, 11000); until(t, 11200); t.move(0, 40, 10, 11210); t.up(0, 11300);
  expect("turning the camera with the button held", "10,10 +1 40,10 -1");
  t.down(0, 10, 10, 12000); t.up(0, 12050); until(t, 12200);
  expect("tap while the camera follows the mouse", "10,10 +1 -1");

  looks = false;
  t.setPages(true);
  t.down(0, 100, 300, 13000); until(t, 13500); t.move(0, 102, 240, 13510); t.move(0, 104, 180, 13520); t.move(0, 104, 250, 13530); t.up(0, 13600);
  expect("moving a page", "100,300 +5 -5 +5 -5 +4 -4");
  t.down(0, 10, 10, 14000); t.up(0, 14050); until(t, 14200);
  expect("tap on a page", "10,10 +1 -1");

  // The keyboard and the place of the picture beside it.
  using monarch_app::arrange;
  auto place = [](const monarch_app::Arrangement& a) {
    g_sent = std::to_string(a.width) + "x" + std::to_string(a.height) + " " + std::to_string(a.x) + "," + std::to_string(a.y) + " " + std::to_string(a.keyboard);
  };
  place(arrange(1600, 720, 3200, 1440, false));
  expect("a game that fits the screen", "1600x720 0,0 0");
  place(arrange(1598, 720, 3200, 1440, false));
  expect("a game that fits but for rounding", "1598x720 0,0 0");
  place(arrange(700, 440, 3200, 1440, false));
  expect("a small window", "977x440 138,0 0");
  place(arrange(700, 440, 3200, 1440, true));
  expect("a small window above the keyboard", "1711x770 505,0 330");
  place(arrange(1600, 720, 1440, 3200, false));
  expect("a phone held upright", "1600x3555 0,1417 0");

  std::vector<monarch_app::Key> keys;
  if (!monarch_app::readKeys("cells 15 5\n30 0 1 1.5 1\n42 1.5 1 2 1\n0 0 4 1 1\n-1 1 4 2 1\n28 13 3 2 1\n", keys)) printf("the list of keys is not read\n"), g_failed = 1;
  monarch_app::Keyboard board(send);
  board.set(keys);
  auto at = [&](int finger, double x, double y, bool down) { if (down) board.down(finger, float(x / 15), float(y / 5)); else board.up(finger); };
  at(0, 1, 1.5, true); at(0, 0, 0, false);
  expect("a letter", "+30 -30");
  at(0, 2, 1.5, true); at(0, 0, 0, false); at(0, 1, 1.5, true); at(1, 14, 3.5, true); at(0, 0, 0, false); at(1, 0, 0, false);
  expect("shift is for one key", "+42 +30 -42 +28 -30 -28");
  at(0, 2, 1.5, true); at(0, 0, 0, false); at(0, 2, 1.5, true); at(0, 0, 0, false);
  for (int i = 0; i < 2; i++) at(0, 1, 1.5, true), at(0, 0, 0, false);
  at(0, 2, 1.5, true); at(0, 0, 0, false);
  expect("shift twice stays", "+42 +30 -30 +30 -30 -42");
  if (at(0, 1.5, 4.5, true); board.takeClosed() || !board.takeLogWanted()) printf("the keyboard does not offer the log\n"), g_failed = 1;
  at(0, 1.5, 4.5, false);
  if (at(0, 0.5, 4.5, true); !board.takeClosed()) printf("the keyboard does not close\n"), g_failed = 1;
  at(0, 0, 0, false); at(0, 9, 0.5, true); at(0, 0, 0, false);
  expect("no key", "");

  if (!g_failed) puts("touch: all gestures send what they should");
  return g_failed;
}
