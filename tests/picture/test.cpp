// Whether the X server shows whole pictures only. A program sends every picture in strips,
// as libX11 does, with pauses in between, and no picture on the screen may have two colours.
// Another one draws the next picture into shared memory as soon as it hears that it may.
// Programs of other processes see OpenGL, the game does not. A child of the game can show an error window with letters.
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include "../../bridge/x11/font.h"
#include "../../bridge/x11/server.h"

using namespace std::chrono_literals;

constexpr int kWidth = 640, kHeight = 1200, kStrips = 12;
constexpr int kLines = (4 * 0xffff - 24) / (4 * kWidth);  // that fit into a request; the last strip is smaller
static_assert((kHeight + kLines - 1) / kLines == kStrips && kHeight % kLines);

constexpr uint32_t kInk = 0x123456;

struct Film final : monarch_x11::Screen {
  std::mutex busy;
  std::vector<uint32_t> colours;  // of the pictures that were shown
  int torn = 0;
  long inked = 0;  // points in the colour of letters, in the last picture
  void show(const uint32_t* pixels, int width, int height, int stride) override {
    std::lock_guard lock(busy);
    if (width != kWidth || height != kHeight) return;
    inked = 0;
    for (int y = 0; y < height; y++) inked += std::count(pixels + y * stride, pixels + y * stride + width, kInk);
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
  int fd;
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
  explicit Program(int connection = monarch_x11::connect()) : fd(connection) {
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
  std::vector<uint32_t> answer() {  // events may come first
    std::vector<uint32_t> b(8);
    do receive(b.data(), 32); while ((b[0] & 0xff) > 1);
    if (!(b[0] & 0xff)) { printf("error %d\n", b[0] >> 8 & 0xff); exit(1); }
    b.resize(8 + b[1]);
    receive(&b[8], b[1] * 4);
    return b;
  }
  int find(std::string_view name) {  // QueryExtension
    std::vector<uint8_t> padded(name.begin(), name.end());
    padded.resize((name.size() + 3) & ~size_t(3));
    request(98, 0, {{2, uint32_t(name.size())}, {2, 0}}, padded);
    const uint32_t b = answer()[2];
    return b & 0xff ? int(b >> 8 & 0xff) : 0;
  }
  void shareMemory() {  // ShmAttach
    extension = find("MIT-SHM");
    if (!extension) { puts("no shared memory"); exit(1); }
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

static void require(bool good, const char* what) { if (!good) { printf("not true: %s\n", what); exit(1); } }

// A program in another process, which comes through a socket with a name.
static void outside() {
  sockaddr_un at{AF_UNIX, "monarch-picture-test"};
  unlink(at.sun_path);
  const int s = socket(AF_UNIX, SOCK_STREAM, 0), fd = socket(AF_UNIX, SOCK_STREAM, 0);
  require(!bind(s, reinterpret_cast<sockaddr*>(&at), sizeof at) && !listen(s, 4), "there is a socket");
  monarch_x11::accept(s);
  require(!connect(fd, reinterpret_cast<sockaddr*>(&at), sizeof at), "the server listens");
  unlink(at.sun_path);
  Program p(fd), game;
  require(!game.find("GLX"), "the game gets no OpenGL from the server");
  const int gl = p.find("GLX"), displays = p.find("RANDR");
  require(gl && displays && game.find("RANDR") == displays, "other programs do, and all learn about the display");

  p.request(gl, 21, {{4, 0}});  // GetFBConfigs
  auto b = p.answer();
  const size_t each = b[3] * 2;
  require(b[2] == 2 && b.size() == 8 + b[2] * each, "there are two configs");
  uint32_t visuals[2] = {};
  for (size_t i = 0; i < 2; i++) for (size_t a = 0; a < each; a += 2) if (b[8 + i * each + a] == 0x800b) visuals[i] = b[9 + i * each + a];
  require(visuals[0] && visuals[1] && visuals[0] != visuals[1], "each has its own visual");
  p.request(gl, 14, {{4, 0}});  // GetVisualConfigs
  b = p.answer();
  require(b[2] == 2 && b.size() == 8 + b[2] * b[3] && b[8] == visuals[0], "the old request says the same");

  p.request(displays, 25, {{4, p.root}});  // GetScreenResourcesCurrent
  b = p.answer();
  const uint32_t screen = b[8], output = b[9];
  p.request(displays, 20, {{4, screen}, {4, 0}});  // GetCrtcInfo
  b = p.answer();
  require(b[4] == (kWidth | kHeight << 16), "the display has the size of the screen");
  p.request(displays, 9, {{4, output}, {4, 0}});  // GetOutputInfo
  b = p.answer();
  require(b[3] == screen, "and is connected");
  p.picture(500, 500us);
  check(g_film.shows(500), "a program of another process");
}

// SDL shows an error window from a child made with fork(), where the server does not run.
static void child() {
  static constexpr char kText[] = "Out of memory! ~";
  int done[2];
  require(!pipe(done), "there is a pipe");
  const pid_t id = fork();
  if (!id) {
    alarm(20);
    Program p;
    if (p.find("MIT-SHM")) _exit(2);  // its memory is not the memory of the server
    static constexpr std::string_view kFont = "-*-*-medium-r-normal--*-120-*-*-*-*-ISO8859-1";
    std::vector<uint8_t> name(kFont.begin(), kFont.end());
    name.resize((name.size() + 3) & ~size_t(3));
    p.request(49, 0, {{2, 100}, {2, uint32_t(kFont.size())}}, name);  // ListFonts
    if ((p.answer()[2] & 0xffff) != 1) _exit(3);
    p.request(45, 0, {{4, p.ids + 1}, {2, uint32_t(kFont.size())}, {2, 0}}, name);  // OpenFont
    p.request(47, 0, {{4, p.ids + 1}});  // QueryFont
    const auto font = p.answer();
    if (font.size() != 15 || font[13] != (monarch_x11::kLetterAscent | monarch_x11::kLetterDescent << 16)) _exit(4);
    p.request(55, 0, {{4, p.ids + 2}, {4, p.ids}, {4, 4}, {4, kInk}});  // CreateGC
    std::vector<uint8_t> text{uint8_t(sizeof kText - 1), 0};
    text.insert(text.end(), kText, kText + sizeof kText - 1);
    text.resize((text.size() + 3) & ~size_t(3));
    p.picture(700, 0us);
    p.request(74, 0, {{4, p.ids}, {4, p.ids + 2}, {2, 100}, {2, 200}}, text);  // PolyText8
    p.ask();
    char c;
    close(done[1]);
    _exit(read(done[0], &c, 1) ? 5 : 0);  // the window stays until the parent has seen it
  }
  long ink = 0;
  for (char c : std::string_view(kText)) for (uint32_t row : monarch_x11::kLetters[c - 0x20]) ink += __builtin_popcount(row);
  bool seen = false;
  for (int i = 0; i < 5000 && !seen; i++, std::this_thread::sleep_for(1ms)) { std::lock_guard lock(g_film.busy); seen = g_film.inked == ink; }
  close(done[1]);
  int status = -1;
  waitpid(id, &status, 0);
  if (status) printf("the child ended with %x\n", status);
  require(!status && seen, "a child of the game shows letters");
  close(done[0]);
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
  outside();
  child();
  Program p;
  size_t before;
  { std::lock_guard lock(g_film.busy); before = g_film.colours.size() + size_t(g_film.torn); }
  for (const auto end = std::chrono::steady_clock::now() + 400ms; std::chrono::steady_clock::now() < end;) p.picture(99, 100us);
  std::lock_guard lock(g_film.busy);
  if (g_film.colours.size() + size_t(g_film.torn) == before) return puts("a program that never pauses is never shown"), 1;
  puts("picture: only whole pictures are shown, other processes can show theirs, and a child of the game letters");
  fflush(stdout);
  _exit(0);  // the server has no end
}
