// Whether the X server shows whole pictures only. A program sends every picture in strips,
// as libX11 does, with pauses in between, and no picture on the screen may have two colours.
// Another one draws the next picture into shared memory as soon as it hears that it may.
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../../bridge/x11/server.h"

using namespace std::chrono_literals;

constexpr int kWidth = 640, kHeight = 1200, kStrips = 12;
constexpr int kLines = (4 * 0xffff - 24) / (4 * kWidth);  // that fit into a request; the last strip is smaller
static_assert((kHeight + kLines - 1) / kLines == kStrips && kHeight % kLines);

struct Film final : monarch_x11::Screen {
  std::mutex busy;
  std::vector<uint32_t> colours;  // of the pictures that were shown
  int torn = 0;
  void show(const uint32_t* pixels, int width, int height, int stride) override {
    std::lock_guard lock(busy);
    if (width != kWidth || height != kHeight) return;
    for (int y = 0; y < height; y++) if (pixels[y * stride] != pixels[0]) { torn++; return; }
    if (colours.empty() || colours.back() != pixels[0]) colours.push_back(pixels[0]);
  }
  uint32_t nativeNumber() override { return 0; }
  Native nativeWindow(std::chrono::nanoseconds) override { return {}; }
  bool shows(uint32_t colour) {
    for (int i = 0; i < 200; i++, std::this_thread::sleep_for(1ms)) {
      std::lock_guard lock(busy);
      if (!colours.empty() && colours.back() == colour) return true;
    }
    return false;
  }
} g_film;

constexpr int kSegment = 77;
uint32_t g_shared[4 * kWidth * kHeight];

struct Program {
  int fd = monarch_x11::connect();
  uint32_t ids = 0, root = 0;
  void send(const std::vector<uint8_t>& b) { for (size_t at = 0; at < b.size();) at += size_t(write(fd, &b[at], b.size() - at)); }
  void receive(void* to, size_t size) { for (size_t at = 0; at < size;) at += size_t(read(fd, static_cast<uint8_t*>(to) + at, size - at)); }
  // Numbers that are {bytes, value}, with the length of the request filled in.
  void request(int opcode, int detail, std::initializer_list<std::pair<int, uint32_t>> fields, const std::vector<uint8_t>& more = {}) {
    std::vector<uint8_t> b{uint8_t(opcode), uint8_t(detail), 0, 0};
    for (auto [size, v] : fields) for (int i = 0; i < size; i++) b.push_back(uint8_t(v >> 8 * i));
    b.insert(b.end(), more.begin(), more.end());
    b[2] = uint8_t(b.size() / 4); b[3] = uint8_t(b.size() / 4 >> 8);
    send(b);
  }
  Program() {
    send({'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    uint8_t head[8];
    receive(head, 8);
    std::vector<uint32_t> rest(size_t(head[6] | head[7] << 8));
    receive(rest.data(), rest.size() * 4);
    ids = rest[1];
    root = rest[(32 + (((rest[4] & 0xffff) + 3) & ~3u) + (rest[5] >> 8 & 0xff) * 8) / 4];
    request(1, 24, {{4, ids}, {4, root}, {2, 0}, {2, 0}, {2, kWidth}, {2, kHeight}, {2, 0}, {2, 1}, {4, 0}, {4, 0}});  // CreateWindow
    request(8, 0, {{4, ids}});  // MapWindow
    ask();
  }
  void ask() {  // GetInputFocus, what XSync sends; events may come first
    request(43, 0, {});
    for (uint8_t b[32];;) { receive(b, 32); if (b[0] == 1) return; }
  }
  void strip(int n, uint32_t colour) {
    const int y = n * kLines, lines = std::min(kLines, kHeight - y);
    std::vector<uint8_t> pixels(size_t(kWidth * lines * 4));
    for (size_t i = 0; i < pixels.size(); i++) pixels[i] = uint8_t(colour >> 8 * (i % 4));
    request(72, 2, {{4, ids}, {4, 0}, {2, kWidth}, {2, uint32_t(lines)}, {2, 0}, {2, uint32_t(y)}, {2, 24 << 8}, {2, 0}}, pixels);
  }
  void shareMemory() {  // ShmAttach
    char name[] = "MIT-SHM";
    request(98, 0, {{2, 7}, {2, 0}}, {name, name + 8});
    uint8_t b[32];
    do receive(b, 32); while (b[0] != 1);
    if (!b[8]) { puts("no shared memory"); exit(1); }
    extension = b[9];
    request(extension, 1, {{4, ids + 1}, {4, kSegment}, {4, 1}});
  }
  void sharedPicture(uint32_t colour) {  // ShmPutImage: the lower right quarter of the memory
    for (int y = kHeight; y < 2 * kHeight; y++) for (int x = kWidth; x < 2 * kWidth; x++) g_shared[y * 2 * kWidth + x] = colour;
    request(extension, 3, {{4, ids}, {4, 0}, {2, 2 * kWidth}, {2, 2 * kHeight}, {2, kWidth}, {2, kHeight}, {2, kWidth}, {2, kHeight}, {2, 0}, {2, 0}, {4, 24 | 2 << 8 | 1 << 16}, {4, ids + 1}, {4, 0}});
    for (uint8_t b[32];;) {
      receive(b, 32);
      if (b[0] == 0) { printf("error %d\n", b[1]); exit(1); }
      if (b[0] == completion) return;
    }
  }
  int extension = 0, completion = 65;
  void picture(uint32_t colour, std::chrono::microseconds pause) { for (int n = 0; n < kStrips; n++) { strip(n, colour); std::this_thread::sleep_for(pause); } }
};

static void check(bool good, const char* what) {
  std::lock_guard lock(g_film.busy);
  if (good && !g_film.torn) return;
  printf("%s: %zu whole pictures, %d torn ones\n", what, g_film.colours.size(), g_film.torn);
  exit(1);
}

int main() {
  monarch_x11::start(g_film, kWidth, kHeight, [](int id, size_t& size) {
    size = sizeof g_shared;
    return id == kSegment ? std::shared_ptr<uint8_t>(reinterpret_cast<uint8_t*>(g_shared), [](uint8_t*) {}) : nullptr;
  });
  {
    Program p;
    p.shareMemory();
    for (uint32_t c = 101; c <= 400; c++) p.sharedPicture(c);
    check(g_film.shows(400), "a program with shared memory");
  }
  {
    Program p;
    for (uint32_t c = 1; c <= 20; c++) {
      p.picture(c, c == 10 ? 8000us : 500us);  // a busy processor makes long pauses
      check(g_film.shows(c), "a program that never asks");
      std::this_thread::sleep_for(10ms);
    }
    for (uint32_t c = 21; c <= 40; c++) {
      p.picture(c, c == 30 ? 7000us : 1000us);  // it may also be slow
      p.ask();
      check(g_film.shows(c), "a program that asks after every picture");
    }
  }
  Program p;
  size_t before;
  { std::lock_guard lock(g_film.busy); before = g_film.colours.size() + size_t(g_film.torn); }
  for (const auto end = std::chrono::steady_clock::now() + 400ms; std::chrono::steady_clock::now() < end;) p.picture(99, 100us);
  std::lock_guard lock(g_film.busy);
  if (g_film.colours.size() + size_t(g_film.torn) == before) return puts("a program that never pauses is never shown"), 1;
  puts("picture: only whole pictures are shown");
  fflush(stdout);
  _exit(0);  // the server has no end
}
