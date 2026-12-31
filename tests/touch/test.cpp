// What every gesture has to send to the game.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../../android/controls.h"
#include "../../android/keyboard.h"
#include "../../android/touch.h"

using monarch_x11::Input;

static std::string g_sent;
static int g_failed = 0;

static void send(const Input& i) {
  if (!g_sent.empty()) g_sent += ' ';
  if (i.kind == Input::Motion || i.kind == Input::Place) g_sent += std::to_string(i.x) + "," + std::to_string(i.y);
  else if (i.kind == Input::Move) g_sent += "by " + std::to_string(i.x) + "," + std::to_string(i.y);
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

// The controls on the glass, 2 wide and 1 high.
static void controls(const std::string& file) {
  using monarch_app::Controls;
  std::ifstream f(file);
  const std::string text{std::istreambuf_iterator<char>(f), {}};
  const auto rigs = monarch_app::readControls(text, "/x/steamapps/common/Brick Rigs/a/b"), others = monarch_app::readControls(text, "/x/steamapps/common/Another/a");
  if (rigs.size() != 16 || others.size() != 14 || rigs[4].word == others[4].word) printf("the list of controls is not read: %zu and %zu\n", rigs.size(), others.size()), g_failed = 1;
  Controls c(send);
  c.set(monarch_app::readControls("game\nstick 0.4 -0.3 0.2\nbutton Fire m1 -0.3 -0.3 0.1\nbutton Jump 57 -0.1 -0.1 0.05\n", ""));
  c.size(2000, 1000);
  auto until = [&](int64_t now) { for (int64_t n; (n = c.next()) >= 0 && n <= now;) c.tick(n); };

  if (c.down(0, 0.4f, 0.7f, 0) || c.down(0, 1.7f, 0.7f, 0) || c.shown().open) printf("controls in a menu\n"), g_failed = 1;
  c.look(true, 100);
  if (!c.shown().open) printf("no controls in the game\n"), g_failed = 1;
  c.down(0, 0.4f, 0.7f, 100); c.move(0, 0.4f, 0.55f, 1000, 200); c.move(0, 0.52f, 0.55f, 1000, 300); c.move(0, 0.6f, 0.7f, 1000, 400);
  expect("walk ahead, then to the right", "+17 +32 -17");
  c.down(1, 1.2f, 0.4f, 500); c.move(1, 1.21f, 0.4f, 1000, 510); c.move(1, 1.21f, 0.3995f, 1000, 520); c.move(1, 1.21f, 0.399f, 1000, 530);
  expect("look around at the same time", "by 10,0 by 0,-1");
  c.up(1, 600); c.up(0, 600);
  expect("stand", "-32");
  c.down(0, 0.1f, 0.5f, 700); c.move(0, 0.1f, 0.5f, 1000, 710);
  if (const auto s = c.shown(); s.stickX != 0.2f || s.stickY != 0.5f) printf("the stick is not where the finger is: %g %g\n", double(s.stickX), double(s.stickY)), g_failed = 1;
  c.up(0, 800); until(1000); g_sent.clear();
  c.down(0, 1.9f, 0.9f, 1000); c.up(0, 1010);
  expect("a short press", "+57");
  until(1100);
  expect("lasts long enough", "-57");
  c.down(0, 1.7f, 0.7f, 1200); c.move(0, 1.71f, 0.7f, 1000, 1210); c.move(0, 1.75f, 0.7f, 1000, 1220); c.up(0, 1400);
  expect("fire and turn with one finger", "+1 by 40,0 -1");
  c.down(0, 1.9f, 0.9f, 2000); c.look(false, 2010); c.look(true, 2020); c.look(false, 2100); c.look(false, 2300);
  expect("the game lets go for a moment", "+57");
  c.look(false, 2500); c.up(0, 2600);
  expect("a menu opens: no key stays down", "-57");
  if (c.shown().open || c.down(0, 1.2f, 0.4f, 2700)) printf("controls stay in a menu\n"), g_failed = 1;
  c.down(0, 0.07f, 0.17f, 3000); c.up(0, 3100); c.down(0, 1.9f, 0.9f, 3200); c.up(0, 3300);
  expect("the switch brings them into a menu", "+57 -57");
  if (c.down(0, 1.2f, 0.4f, 3400)) printf("the finger is not a mouse beside the controls\n"), g_failed = 1;
  c.down(0, 0.07f, 0.17f, 3500); c.up(0, 3600);
  if (c.shown().open) printf("the switch does not hide them\n"), g_failed = 1;
}

int main(int, char** argv) {
  controls(argv[1]);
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
