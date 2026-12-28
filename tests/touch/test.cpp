// What every gesture has to send to the game.
#include <cstdio>
#include <string>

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

  if (!g_failed) puts("touch: all gestures send what they should");
  return g_failed;
}
