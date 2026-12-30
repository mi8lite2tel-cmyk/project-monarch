// The core protocol of X11, as far as games need it. Requests and events are laid
// out as in "X Window System Protocol", X Version 11. There is one screen with
// 24-bit colour and one font. The extensions are BIG-REQUESTS, MIT-SHM, RANDR and, for other
// processes, GLX; for everything else libraries use the core protocol. The server also does what is left of a window manager: it gives the
// newest window the focus and makes windows fill the screen when they ask for it.
#include "server.h"

#include "font.h"
#include "glx.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace monarch_x11 {
namespace {

enum : uint32_t { kRoot = 0x40, kColormap = 0x41, kVisual24 = 0x42, kVisual32 = 0x43, kManager = 0x44, kOutput = 0x45, kCrtc = 0x46, kMode = 0x47, kFirstClient = 0x200000, kIdsPerClient = 0x200000 };
enum Event : uint8_t { KeyPress = 2, KeyRelease, ButtonPress, ButtonRelease, MotionNotify, EnterNotify, LeaveNotify, FocusIn, FocusOut, Expose = 12, NoExposure = 14, DestroyNotify = 17, UnmapNotify, MapNotify, ReparentNotify = 21, ConfigureNotify, PropertyNotify = 28, SelectionClear, SelectionNotify = 31, ClientMessage = 33 };
enum Mask : uint32_t { KeyPressMask = 1, KeyReleaseMask = 2, ButtonPressMask = 4, ButtonReleaseMask = 8, EnterMask = 0x10, LeaveMask = 0x20, MotionMask = 0x40, ButtonMotionMask = 0x2000, ExposureMask = 0x8000, StructureMask = 0x20000, SubstructureMask = 0x80000, FocusMask = 0x200000, PropertyMask = 0x400000 };
enum Error : uint8_t { BadValue = 2, BadWindow = 3, BadAtom = 5, BadMatch = 8, BadDrawable = 9, BadAccess = 10, BadName = 15, BadLength = 16, BadImplementation = 17 };
enum Atom : uint32_t { None = 0, ATOM = 4, CARDINAL = 6, WINDOW = 33 };
constexpr uint32_t kBiggest = 64 << 20;  // bytes of one request
constexpr uint8_t kBigRequests = 133, kSharedMemory = 134, kShmCompletion = 65, kBadSegment = 128;
constexpr uint8_t kGl = 135, kGlEvents = 66, kGlErrors = 129, kDisplays = 136, kDisplayEvents = 90, kDisplayErrors = 150;
constexpr int kMinKey = 8, kMaxKey = 255;
constexpr int kNever = 30;  // a finger moves up to 24 times during a picture of a slow game

// ---- keyboard: a US layout, keysyms without and with Shift for every Linux key

struct Keys {
  uint32_t of[256][2] = {};
  Keys() {
    auto row = [&](int first, const char* plain, const char* shifted) { for (int i = 0; plain[i]; i++) set(first + i, uint8_t(plain[i]), uint8_t(shifted[i])); };
    row(2, "1234567890-=", "!@#$%^&*()_+");
    row(16, "qwertyuiop[]", "QWERTYUIOP{}");
    row(30, "asdfghjkl;'`", "ASDFGHJKL:\"~");
    row(43, "\\zxcvbnm,./", "|ZXCVBNM<>?");
    set(57, ' ', ' ');
    set(86, '<', '>');
    static constexpr struct { uint8_t key; uint16_t plain, shifted; } kOther[] = {
        {1, 0xff1b, 0}, {14, 0xff08, 0}, {15, 0xff09, 0xfe20}, {28, 0xff0d, 0}, {29, 0xffe3, 0}, {42, 0xffe1, 0}, {54, 0xffe2, 0}, {55, 0xffaa, 0}, {56, 0xffe9, 0}, {58, 0xffe5, 0},
        {69, 0xff7f, 0}, {70, 0xff14, 0}, {71, 0xff95, 0xffb7}, {72, 0xff97, 0xffb8}, {73, 0xff9a, 0xffb9}, {74, 0xffad, 0}, {75, 0xff96, 0xffb4}, {76, 0xff9d, 0xffb5},
        {77, 0xff98, 0xffb6}, {78, 0xffab, 0}, {79, 0xff9c, 0xffb1}, {80, 0xff99, 0xffb2}, {81, 0xff9b, 0xffb3}, {82, 0xff9e, 0xffb0}, {83, 0xff9f, 0xffae}, {87, 0xffc8, 0}, {88, 0xffc9, 0},
        {96, 0xff8d, 0}, {97, 0xffe4, 0}, {98, 0xffaf, 0}, {99, 0xff61, 0}, {100, 0xffea, 0}, {102, 0xff50, 0}, {103, 0xff52, 0}, {104, 0xff55, 0}, {105, 0xff51, 0}, {106, 0xff53, 0},
        {107, 0xff57, 0}, {108, 0xff54, 0}, {109, 0xff56, 0}, {110, 0xff63, 0}, {111, 0xffff, 0}, {119, 0xff13, 0}, {125, 0xffeb, 0}, {126, 0xffec, 0}, {127, 0xff67, 0}};
    for (auto& k : kOther) set(k.key, k.plain, k.shifted ? k.shifted : k.plain);
    for (int i = 0; i < 10; i++) set(59 + i, 0xffbe + uint32_t(i), 0xffbe + uint32_t(i));  // F1 to F10
  }
  void set(int key, uint32_t plain, uint32_t shifted) { of[key + 8][0] = plain; of[key + 8][1] = shifted; }  // X key codes start at 8
};
constexpr struct { uint8_t key; uint16_t modifier; } kModifiers[] = {{42, 1}, {54, 1}, {58, 2}, {29, 4}, {97, 4}, {56, 8}, {100, 8}, {69, 16}, {125, 64}, {126, 64}};

// ---- messages

struct Reader {  // the data of one request; reads past the end give zeros
  const uint8_t *at, *end;
  template <class T> T take() {
    T v{};
    if (size_t(end - at) >= sizeof v) memcpy(&v, at, sizeof v);
    at += std::min(sizeof v, size_t(end - at));
    return v;
  }
  uint32_t u32() { return take<uint32_t>(); }
  uint16_t u16() { return take<uint16_t>(); }
  int16_t s16() { return take<int16_t>(); }
  uint8_t u8() { return take<uint8_t>(); }
  void skip(size_t n) { at += std::min(n, left()); }
  size_t left() const { return size_t(end - at); }
};

struct Message {
  std::vector<uint8_t> bytes;
  template <class T> Message& put(T v) { auto* p = reinterpret_cast<const uint8_t*>(&v); bytes.insert(bytes.end(), p, p + sizeof v); return *this; }
  Message& u32(uint64_t v) { return put(uint32_t(v)); }
  Message& u16(int v) { return put(uint16_t(v)); }
  Message& u8(int v) { return put(uint8_t(v)); }
  Message& zeros(size_t n) { bytes.resize(bytes.size() + n); return *this; }
  Message& data(const void* p, size_t n) { auto* b = static_cast<const uint8_t*>(p); bytes.insert(bytes.end(), b, b + n); return zeros(-n & 3); }
};

struct Client {
  int fd = -1;
  uint32_t ids = 0;  // first resource number of this client
  bool greeted = false, gone = false, bigRequests = false;
  bool outside = false;  // another process, with its own OpenGL
  FindMemory findMemory = nullptr;
  bool drawing = false;  // the picture may be unfinished
  bool more = false;     // and certainly is
  bool asks = false;     // ends its pictures with a question, as XSync does
  uint16_t sequence = 0;
  std::vector<uint8_t> in, out;
};

struct Picture {
  int width = 0, height = 0, depth = 24;
  std::vector<uint32_t> pixels;  // empty: nothing was drawn, or not in true colour
  bool draw() {
    if (depth < 24 || int64_t(width) * height > 1 << 25) return false;  // no screen is that large
    if (pixels.empty()) pixels.resize(size_t(width) * size_t(height));
    return true;
  }
};

struct Property { uint32_t type; uint8_t format; std::vector<uint8_t> data; };

struct Window : Picture {
  uint32_t id = 0, background = 0, visual = kVisual24;
  Window* parent = nullptr;
  std::vector<Window*> children;  // bottom to top
  int x = 0, y = 0, border = 0;
  bool mapped = false, overrideRedirect = false, inputOnly = false, fullscreen = false;
  struct { int x, y, width, height; } before = {};  // it filled the screen
  std::map<Client*, uint32_t> masks;
  std::map<uint32_t, Property> properties;
};

struct Rect { int x, y, width, height; };

class Server {
 public:
  Server(Screen& s, int w, int h) : screen(s), wake(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    static constexpr const char* kNames[] = {"PRIMARY", "SECONDARY", "ARC", "ATOM", "BITMAP", "CARDINAL", "COLORMAP", "CURSOR", "CUT_BUFFER0", "CUT_BUFFER1", "CUT_BUFFER2", "CUT_BUFFER3", "CUT_BUFFER4", "CUT_BUFFER5", "CUT_BUFFER6", "CUT_BUFFER7",
        "DRAWABLE", "FONT", "INTEGER", "PIXMAP", "POINT", "RECTANGLE", "RESOURCE_MANAGER", "RGB_COLOR_MAP", "RGB_BEST_MAP", "RGB_BLUE_MAP", "RGB_DEFAULT_MAP", "RGB_GRAY_MAP", "RGB_GREEN_MAP", "RGB_RED_MAP", "STRING", "VISUALID", "WINDOW",
        "WM_COMMAND", "WM_HINTS", "WM_CLIENT_MACHINE", "WM_ICON_NAME", "WM_ICON_SIZE", "WM_NAME", "WM_NORMAL_HINTS", "WM_SIZE_HINTS", "WM_ZOOM_HINTS", "MIN_SPACE", "NORM_SPACE", "MAX_SPACE", "END_SPACE", "SUPERSCRIPT_X", "SUPERSCRIPT_Y",
        "SUBSCRIPT_X", "SUBSCRIPT_Y", "UNDERLINE_POSITION", "UNDERLINE_THICKNESS", "STRIKEOUT_ASCENT", "STRIKEOUT_DESCENT", "ITALIC_ANGLE", "X_HEIGHT", "QUAD_WIDTH", "WEIGHT", "POINT_SIZE", "RESOLUTION", "COPYRIGHT", "NOTICE", "FONT_NAME", "FAMILY_NAME",
        "FULL_NAME", "CAP_HEIGHT", "WM_CLASS", "WM_TRANSIENT_FOR"};
    for (auto* n : kNames) atom(n);
    root = &add(kRoot, nullptr);
    root->width = w; root->height = h; root->mapped = true;
    pointerX = w / 2; pointerY = h / 2;
    under = root;
    Window& manager = add(kManager, root);
    manager.width = manager.height = 1; manager.inputOnly = true;
    const uint32_t check = kManager, area[] = {0, 0, uint32_t(w), uint32_t(h)}, one = 1, zero = 0;
    const uint32_t supported[] = {netState = atom("_NET_WM_STATE"), netFullscreen = atom("_NET_WM_STATE_FULLSCREEN"), netActive = atom("_NET_ACTIVE_WINDOW"), atom("_NET_FRAME_EXTENTS")};
    for (Window* o : {root, &manager}) set(*o, atom("_NET_SUPPORTING_WM_CHECK"), WINDOW, &check, 1);
    set(*root, atom("_NET_SUPPORTED"), ATOM, supported, std::size(supported));
    set(*root, atom("_NET_WORKAREA"), CARDINAL, area, 4);
    set(*root, atom("_NET_NUMBER_OF_DESKTOPS"), CARDINAL, &one, 1);
    set(*root, atom("_NET_CURRENT_DESKTOP"), CARDINAL, &zero, 1);
  }

  void run() {
    for (;;) {
      std::vector<pollfd> wait{{wake, POLLIN, 0}};
      for (auto& c : clients) wait.push_back({c->fd, short(POLLIN | (c->out.empty() ? 0 : POLLOUT)), 0});
      if (poll(wait.data(), wait.size(), timeUntilShown()) < 0 && errno != EINTR) return;
      std::lock_guard lock(busy);
      takeWaiting();
      for (size_t i = 1; i < wait.size(); i++) if (wait[i].revents & (POLLIN | POLLHUP | POLLERR)) receive(*clients[i - 1]);
      for (auto& c : clients) flush(*c);  // the program can go on with the next picture
      if (changed && finished()) { changed = false; show(); }
      for (size_t i = clients.size(); i-- > 0;) if (clients[i]->gone) remove(i);
    }
  }

  Screen& screen;

  // ---- called by other threads
  void pictureSize(int& width, int& height) {
    std::lock_guard lock(busy);
    Rect v = view();
    width = v.width; height = v.height;
  }
  bool turnsCamera() const { return looking; }
  bool size(uint32_t id, int& width, int& height) {
    std::lock_guard lock(busy);
    Window* w = find(id);
    if (w) width = w->width, height = w->height;
    return w;
  }
  void enqueue(const Input* input, int fd, FindMemory memory = nullptr, bool outside = false) {
    {
      std::lock_guard lock(mutex);
      if (input) inputs.push_back(*input);
      else if (fd >= 0) arrivals.push_back({fd, memory, outside});
      else again = true;
    }
    uint64_t one = 1;
    if (write(wake, &one, sizeof one) < 0) {}  // full: the server is awake anyway
  }

 private:
  int wake;
  std::mutex mutex;  // guards the next three
  std::vector<Input> inputs;
  struct Arrival { int fd; FindMemory memory; bool outside; };
  std::vector<Arrival> arrivals;
  bool again = false;  // show the picture although nothing changed
  std::mutex busy;   // guards everything below

  std::vector<std::unique_ptr<Client>> clients;
  uint32_t nextIds = kFirstClient;
  std::map<uint32_t, Window> windows;
  std::map<uint32_t, Picture> pixmaps;
  struct Colours { uint32_t front = 0, back = 0xffffff; };
  std::map<uint32_t, Colours> colours;  // of graphics contexts
  std::set<std::string> said;           // texts of the game that are in the log
  struct Shared { std::shared_ptr<uint8_t> bytes; size_t size = 0; };
  std::map<uint32_t, Shared> shared;
  std::map<uint32_t, uint32_t> glContexts, glDrawables;  // the config of one, the window of the other
  std::map<std::string, uint32_t, std::less<>> atoms;
  std::vector<std::string> names{""};
  std::map<uint32_t, std::pair<uint32_t, Client*>> selections;
  uint32_t netState, netFullscreen, netActive;
  Window *root, *under = nullptr, *focus = nullptr, *shown = nullptr;  // shown: the main window
  struct { Window* window = nullptr; Client* client = nullptr; uint32_t mask = 0; bool ownerEvents = false, implicit = false; } grab;
  int pointerX = 0, pointerY = 0;
  int inputX = 0, inputY = 0;  // where the last Motion or Place was
  int unanswered = kNever;     // movements since the program put the pointer back while it held it
  std::atomic<bool> looking = false;
  uint16_t state = 0;  // modifiers and buttons that are held
  uint8_t held[32] = {};
  std::vector<uint32_t> frame;
  using Clock = std::chrono::steady_clock;
  bool changed = false;
  Clock::time_point changedSince, lastDrawn;
  const Keys keys;
  const bool trace = getenv("MONARCH_X11_TRACE");

  static uint32_t now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint32_t(t.tv_sec * 1000 + t.tv_nsec / 1000000);
  }

  // ---- when the picture is finished
  //
  // libX11 cuts a large picture into requests of 256 KB, and they do not arrive all at once.
  // Shown as they come, one picture would be a dozen torn ones, each of them waiting for the
  // display. A program that asks for something, as XSync does, has finished. One that never
  // asks has finished when it pauses. On a busy processor there are pauses inside a picture
  // too, but a request that had no room for another line of it says that the rest is coming.

  static constexpr size_t kLongestRequest = 4 * 0xffff;
  static constexpr auto kPause = std::chrono::milliseconds(5), kLongest = std::chrono::milliseconds(100);

  void change() {
    if (!changed) changedSince = Clock::now();
    changed = true;
  }
  void drew(Client& c, uint32_t id, bool more = false) {
    if (!find(id)) return;
    change();
    c.drawing = true;
    c.more = more;
    lastDrawn = Clock::now();
  }
  Clock::time_point end(const Client& c) const {  // of the wait for its picture
    if (c.more) return std::min(lastDrawn + kLongest, changedSince + 10 * kLongest);
    return c.asks ? changedSince + kLongest : std::min(lastDrawn + kPause, changedSince + kLongest);
  }
  bool finished() {
    bool all = true;
    for (auto& c : clients) all &= !(c->drawing = c->drawing && Clock::now() < end(*c));
    return all;
  }
  int timeUntilShown() const {
    if (!changed) return -1;
    auto next = Clock::time_point::max();
    for (auto& c : clients) if (c->drawing) next = std::min(next, end(*c));
    if (next == Clock::time_point::max()) return 0;
    return std::max(0, int(std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now()).count()));
  }

  // ---- connections

  void takeWaiting() {
    uint64_t n;
    if (read(wake, &n, sizeof n) < 0) return;
    std::vector<Input> events;
    std::vector<Arrival> fds;
    { std::lock_guard lock(mutex); events.swap(inputs); fds.swap(arrivals); if (std::exchange(again, false)) change(); }
    for (auto [fd, memory, outside] : fds) {
      auto& c = *clients.emplace_back(std::make_unique<Client>());
      c.fd = fd;
      c.outside = outside;
      c.findMemory = memory;
      c.ids = nextIds;
      nextIds += kIdsPerClient;
    }
    for (auto& e : events) take(e);
  }

  void receive(Client& c) {
    for (;;) {
      size_t had = c.in.size();
      c.in.resize(had + (256 << 10));
      ssize_t n = recv(c.fd, c.in.data() + had, c.in.size() - had, MSG_DONTWAIT);
      c.in.resize(had + size_t(std::max<ssize_t>(n, 0)));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      if (n <= 0) { c.gone = true; return; }
      if (c.drawing) lastDrawn = Clock::now();
      if (size_t(n) < (256 << 10)) break;
    }
    size_t at = 0;
    while (size_t used = c.greeted ? request(c, at) : greet(c)) at += used;
    c.in.erase(c.in.begin(), c.in.begin() + ptrdiff_t(at));
  }

  void flush(Client& c) {
    while (!c.out.empty()) {
      ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK) c.gone = true; return; }
      c.out.erase(c.out.begin(), c.out.begin() + n);
    }
  }

  void remove(size_t index) {
    Client* c = clients[index].get();
    auto mine = [&](uint32_t id) { return id - c->ids < kIdsPerClient; };
    std::vector<uint32_t> old;
    for (auto& [id, w] : windows) if (mine(id)) old.push_back(id);
    for (uint32_t id : old) destroy(id);
    for (auto& [id, w] : windows) w.masks.erase(c);
    std::erase_if(pixmaps, [&](auto& p) { return mine(p.first); });
    std::erase_if(colours, [&](auto& p) { return mine(p.first); });
    std::erase_if(shared, [&](auto& p) { return mine(p.first); });
    std::erase_if(glContexts, [&](auto& p) { return mine(p.first); });
    std::erase_if(glDrawables, [&](auto& p) { return mine(p.first); });
    std::erase_if(selections, [&](auto& s) { return s.second.second == c; });
    if (grab.client == c) grab = {};
    close(c->fd);
    clients.erase(clients.begin() + ptrdiff_t(index));
  }

  size_t greet(Client& c) {
    if (c.in.size() < 12) return 0;
    uint16_t name, data;
    memcpy(&name, &c.in[6], 2);
    memcpy(&data, &c.in[8], 2);
    size_t size = 12 + ((name + 3u) & ~3u) + ((data + 3u) & ~3u);
    if (c.in.size() < size) return 0;
    if (c.in[0] != 'l') { c.gone = true; return 0; }  // big-endian
    static constexpr char kVendor[] = "Monarch";
    static constexpr uint8_t kFormats[][3] = {{1, 1, 32}, {8, 8, 32}, {24, 32, 32}, {32, 32, 32}};
    Message m;
    m.u32(1).u32(c.ids).u32(kIdsPerClient - 1).u32(0).u16(sizeof kVendor - 1).u16(kLongestRequest / 4).u8(1).u8(std::size(kFormats)).u8(0).u8(0).u8(32).u8(32).u8(kMinKey).u8(kMaxKey).u32(0);
    m.data(kVendor, sizeof kVendor - 1);
    for (auto& f : kFormats) m.u8(f[0]).u8(f[1]).u8(f[2]).zeros(5);
    m.u32(kRoot).u32(kColormap).u32(0xffffff).u32(0).u32(0).u16(root->width).u16(root->height).u16(root->width * 254 / 960).u16(root->height * 254 / 960).u16(1).u16(1).u32(kVisual24).u8(0).u8(0).u8(24).u8(3);
    auto visual = [&](uint32_t id) { m.u32(id).u8(4).u8(8).u16(256).u32(0xff0000).u32(0xff00).u32(0xff).u32(0); };
    m.u8(24).u8(0).u16(1).u32(0); visual(kVisual24);
    m.u8(1).u8(0).u16(0).u32(0);
    m.u8(32).u8(0).u16(1).u32(0); visual(kVisual32);
    Message head;
    head.u8(1).u8(0).u16(11).u16(0).u16(int(m.bytes.size() / 4));
    c.out.insert(c.out.end(), head.bytes.begin(), head.bytes.end());
    c.out.insert(c.out.end(), m.bytes.begin(), m.bytes.end());
    c.greeted = true;
    return size;
  }

  // ---- answers

  // `m` is what follows the first eight bytes.
  void reply(Client& c, int data, Message m) {
    if (std::exchange(c.drawing, false)) c.asks = true;
    if (m.bytes.size() < 24) m.zeros(24 - m.bytes.size());
    Message head;
    head.u8(1).u8(data).u16(c.sequence).u32((m.bytes.size() - 24) / 4);
    c.out.insert(c.out.end(), head.bytes.begin(), head.bytes.end());
    c.out.insert(c.out.end(), m.bytes.begin(), m.bytes.end());
  }
  void error(Client& c, Error code, uint32_t value, int opcode, int minor = 0) {
    if (trace) fprintf(stderr, "x11: error %d for request %d, value 0x%x\n", code, opcode, value);
    Message m;
    m.u8(0).u8(code).u16(c.sequence).u32(value).u16(minor).u8(opcode).zeros(21);
    c.out.insert(c.out.end(), m.bytes.begin(), m.bytes.end());
  }
  // `m` is what follows the sequence number.
  void event(Client& c, int type, int detail, Message m) {
    if (trace) fprintf(stderr, "x11: event %d\n", type);
    Message head;
    head.u8(type).u8(detail).u16(c.sequence);
    m.bytes.resize(28);
    c.out.insert(c.out.end(), head.bytes.begin(), head.bytes.end());
    c.out.insert(c.out.end(), m.bytes.begin(), m.bytes.end());
  }
  // To everybody who asked for it at this window. True: somebody did.
  bool tell(Window& w, uint32_t mask, int type, int detail, const Message& m) {
    bool any = false;
    for (auto& [c, wanted] : w.masks) if (wanted & mask) { event(*c, type, detail, m); any = true; }
    return any;
  }
  // Changes of a window go to the window and to its parent; `m` starts after the first field.
  void tellStructure(Window& w, int type, const Message& m) {
    tell(w, StructureMask, type, 0, Message().u32(w.id).u32(w.id).data(m.bytes.data(), m.bytes.size()));
    if (w.parent) tell(*w.parent, SubstructureMask, type, 0, Message().u32(w.parent->id).u32(w.id).data(m.bytes.data(), m.bytes.size()));
  }

  // ---- names and properties

  uint32_t atom(std::string_view name, bool create = true) {
    if (auto at = atoms.find(name); at != atoms.end()) return at->second;
    if (!create) return None;
    names.emplace_back(name);
    return atoms[names.back()] = uint32_t(names.size() - 1);
  }
  void set(Window& w, uint32_t property, uint32_t type, const uint32_t* values, size_t n) {
    auto* p = reinterpret_cast<const uint8_t*>(values);
    w.properties[property] = {type, 32, {p, p + n * 4}};
    tellProperty(w, property, false);
  }
  void tellProperty(Window& w, uint32_t property, bool deleted) { tell(w, PropertyMask, PropertyNotify, 0, Message().u32(w.id).u32(property).u32(now()).u8(deleted)); }
  bool hasAtom(Window& w, uint32_t property, uint32_t value) {
    auto p = w.properties.find(property);
    if (p == w.properties.end() || p->second.format != 32) return false;
    for (size_t i = 0; i + 4 <= p->second.data.size(); i += 4) if (!memcmp(&p->second.data[i], &value, 4)) return true;
    return false;
  }

  // ---- windows

  Window& add(uint32_t id, Window* parent) {
    Window& w = windows[id];
    w.id = id;
    w.parent = parent;
    if (parent) parent->children.push_back(&w);
    return w;
  }
  Window* find(uint32_t id) { auto w = windows.find(id); return w == windows.end() ? nullptr : &w->second; }
  Picture* drawable(uint32_t id) {
    if (auto p = pixmaps.find(id); p != pixmaps.end()) return &p->second;
    return find(id);
  }
  static bool visible(const Window* w) { for (; w; w = w->parent) if (!w->mapped) return false; return true; }
  static void toRoot(const Window* w, int& x, int& y) { for (; w; w = w->parent) { x += w->x; y += w->y; } }
  Window* at(int x, int y) {
    Window* w = root;
    for (bool deeper = true; deeper;) {
      deeper = false;
      for (size_t i = w->children.size(); i-- > 0;) {
        Window* c = w->children[i];
        if (!c->mapped || x < c->x || y < c->y || x >= c->x + c->width || y >= c->y + c->height) continue;
        x -= c->x; y -= c->y;
        w = c;
        deeper = true;
        break;
      }
    }
    return w;
  }
  void raise(Window& w) {
    if (!w.parent) return;
    auto& s = w.parent->children;
    s.erase(std::find(s.begin(), s.end(), &w));
    s.push_back(&w);
    change();
  }

  void configure(Window& w, Rect r) {
    bool resized = r.width != w.width || r.height != w.height;
    if (resized && !w.pixels.empty()) {
      Picture old = std::move(static_cast<Picture&>(w));
      static_cast<Picture&>(w) = {r.width, r.height, old.depth, {}};
      w.draw();
      copy(old, 0, 0, w, 0, 0, std::min(old.width, r.width), std::min(old.height, r.height));
    }
    w.x = r.x; w.y = r.y; w.width = r.width; w.height = r.height;
    tellStructure(w, ConfigureNotify, Message().u32(0).u16(w.x).u16(w.y).u16(w.width).u16(w.height).u16(w.border).u8(w.overrideRedirect).zeros(1));
    if (resized && visible(&w)) expose(w);
    change();
    cross();
  }
  void expose(Window& w) {
    if (!w.inputOnly) tell(w, ExposureMask, Expose, 0, Message().u32(w.id).u16(0).u16(0).u16(w.width).u16(w.height).u16(0));
    for (Window* c : w.children) if (c->mapped) expose(*c);
  }
  void setFullscreen(Window& w, bool on) {
    if (on == w.fullscreen) return;
    w.fullscreen = on;
    set(w, netState, ATOM, &netFullscreen, on);
    if (on) w.before = {w.x, w.y, w.width, w.height};
    configure(w, on ? Rect{0, 0, root->width, root->height} : Rect{w.before.x, w.before.y, w.before.width, w.before.height});
  }
  bool managed(const Window& w) const { return w.parent == root && !w.overrideRedirect && !w.inputOnly; }
  void map(Window& w) {
    if (w.mapped) return;
    if (managed(w)) {
      const uint32_t normal[] = {1, 0}, none[4] = {};
      set(w, atom("WM_STATE"), atom("WM_STATE"), normal, 2);
      set(w, atom("_NET_FRAME_EXTENTS"), CARDINAL, none, 4);
      raise(w);
    }
    w.mapped = true;
    tellStructure(w, MapNotify, Message().u8(w.overrideRedirect).zeros(3));
    if (visible(&w)) expose(w);
    change();
    if (managed(w)) {
      shown = &w;
      if (hasAtom(w, netState, netFullscreen)) setFullscreen(w, true);
      setFocus(&w);
    }
    cross();
  }
  void bringUp(Window& w) {
    raise(w);
    if (managed(w)) shown = &w;
    setFocus(&w);
    cross();
  }
  void unmap(Window& w) {
    if (!w.mapped) return;
    w.mapped = false;
    tellStructure(w, UnmapNotify, Message().u8(0).zeros(3));
    change();
    leave(w);
  }
  // The window is not visible any more: the pointer, the focus and grabs go elsewhere.
  void leave(Window& w) {
    if (grab.window && !visible(grab.window)) grab = {};
    if (focus && !visible(focus)) {
      focus = nullptr;
      for (Window* c : root->children) if (c->mapped && managed(*c)) focus = c;
      if (focus) tellFocus(FocusIn);
    }
    if (shown == &w) {
      shown = nullptr;
      for (Window* c : root->children) if (c->mapped && managed(*c)) shown = c;
    }
    cross();
  }
  void destroy(uint32_t id) {
    Window* w = find(id);
    if (!w || w == root) return;
    while (!w->children.empty()) destroy(w->children.back()->id);
    unmap(*w);
    tellStructure(*w, DestroyNotify, {});
    std::erase(w->parent->children, w);
    if (under == w) under = nullptr;
    if (shown == w) shown = nullptr;
    if (focus == w) focus = nullptr;
    if (grab.window == w) grab = {};
    std::erase_if(selections, [&](auto& s) { return s.second.first == id; });
    windows.erase(id);
  }

  // ---- focus, pointer and keyboard

  void tellFocus(int type) { if (focus) tell(*focus, FocusMask, type, 3 /* nonlinear */, Message().u32(focus->id).u8(0)); }
  void setFocus(Window* w) {
    if (w == focus) return;
    tellFocus(FocusOut);
    focus = w;
    tellFocus(FocusIn);
    const uint32_t id = w ? w->id : 0;
    set(*root, netActive, WINDOW, &id, 1);
  }

  Message pointerMessage(const Window& w, uint16_t held) {
    int x = 0, y = 0;
    toRoot(&w, x, y);
    return Message().u32(now()).u32(kRoot).u32(w.id).u32(0).u16(pointerX).u16(pointerY).u16(pointerX - x).u16(pointerY - y).u16(held);
  }
  void cross() {  // enter and leave events when another window is under the pointer
    Window* now = at(pointerX, pointerY);
    if (now == under) return;
    auto tellCrossing = [&](Window& w, uint32_t mask, int type) { tell(w, mask, type, 3, pointerMessage(w, state).u8(0).u8(focus == &w ? 3 : 2)); };
    if (under) tellCrossing(*under, LeaveMask, LeaveNotify);
    under = now;
    tellCrossing(*under, EnterMask, EnterNotify);
  }
  // Goes to the grabbing client, or up from the window under the pointer until somebody wants it.
  Window* point(uint32_t mask, int type, int detail, uint16_t held) {
    if (grab.window && !(grab.ownerEvents && under && under->masks.count(grab.client) && under->masks[grab.client] & mask)) {
      if (grab.mask & mask) event(*grab.client, type, detail, pointerMessage(*grab.window, held).u8(1));
      return grab.window;
    }
    for (Window* w = under; w; w = w->parent) if (tell(*w, mask, type, detail, pointerMessage(*w, held).u8(1))) return w;
    return nullptr;
  }
  void move(int x, int y) {
    x = std::clamp(x, 0, root->width - 1);
    y = std::clamp(y, 0, root->height - 1);
    if (x == pointerX && y == pointerY) return;
    pointerX = x; pointerY = y;
    cross();
    point(MotionMask | (state & 0x1f00 ? ButtonMotionMask | (state & 0x1f00) : 0), MotionNotify, 0, state);
  }
  bool looksAround() { return looking = grab.client && !grab.implicit && unanswered < kNever; }
  void take(const Input& i) {
    switch (i.kind) {
      case Input::Motion: case Input::Place: {
        const int byX = i.x - inputX, byY = i.y - inputY;
        inputX = i.x; inputY = i.y;
        Rect v = view();
        if (!looksAround()) move(v.x + i.x, v.y + i.y);
        else if (i.kind == Input::Motion) move(pointerX + byX, pointerY + byY);
        if (unanswered < kNever) unanswered++;
        break;
      }
      case Input::Move: move(pointerX + i.x, pointerY + i.y); break;
      case Input::Button: {
        if (i.code < 1 || i.code > 9) break;
        uint16_t before = state, bit = uint16_t(i.code <= 5 ? 0x80 << i.code : 0);
        if (i.down) {
          Window* w = point(ButtonPressMask, ButtonPress, i.code, before);
          state |= bit;
          if (w && !grab.window) for (auto& [c, mask] : w->masks) if (mask & ButtonPressMask) { grab.window = w; grab.client = c; grab.mask = mask; grab.implicit = true; grab.ownerEvents = false; break; }
        } else {
          point(ButtonReleaseMask, ButtonRelease, i.code, before);
          state &= uint16_t(~bit);
          if (grab.implicit && !(state & 0x1f00)) { grab = {}; cross(); }
        }
        break;
      }
      case Input::Key: {
        if (i.code < 1 || i.code > kMaxKey - 8) break;
        int key = i.code + 8;
        uint16_t before = state;
        for (auto& m : kModifiers) if (m.key == i.code) {
          if (m.modifier == 2 || m.modifier == 16) state ^= i.down ? m.modifier : 0;  // Caps Lock and Num Lock
          else if (i.down) state |= m.modifier;
          else state &= uint16_t(~m.modifier);
        }
        if (i.down) held[key / 8] |= uint8_t(1 << key % 8);
        else held[key / 8] &= uint8_t(~(1 << key % 8));
        if (Window* w = focus ? focus : under) tell(*w, i.down ? KeyPressMask : KeyReleaseMask, i.down ? KeyPress : KeyRelease, key, pointerMessage(*w, before).u8(1));
        break;
      }
      case Input::Next:
        for (Window* c : root->children)
          if (c->mapped && managed(*c)) {
            if (c != shown) bringUp(*c);
            break;
          }
        break;
      case Input::Close: {
        uint32_t protocols = atom("WM_PROTOCOLS"), close = atom("WM_DELETE_WINDOW");
        if (focus && hasAtom(*focus, protocols, close)) for (auto& c : clients) if (focus->id - c->ids < kIdsPerClient) event(*c, ClientMessage, 32, Message().u32(focus->id).u32(protocols).u32(close).u32(now()));
        break;
      }
    }
  }

  // ---- pictures

  static Rect clip(Rect r, int width, int height) {
    int right = std::min(r.x + r.width, width), bottom = std::min(r.y + r.height, height);
    r.x = std::max(r.x, 0); r.y = std::max(r.y, 0);
    return {r.x, r.y, std::max(right - r.x, 0), std::max(bottom - r.y, 0)};
  }
  static void copy(const Picture& from, int fx, int fy, Picture& to, int tx, int ty, int w, int h) {
    Rect r = clip({tx, ty, w, h}, to.width, to.height);
    Rect s = clip({r.x - tx + fx, r.y - ty + fy, r.width, r.height}, from.width, from.height);
    tx += s.x - fx; ty += s.y - fy;
    auto line = [&](int y) { memmove(&to.pixels[size_t(ty + y) * size_t(to.width) + size_t(tx)], &from.pixels[size_t(s.y + y) * size_t(from.width) + size_t(s.x)], size_t(s.width) * 4); };
    if (s.width <= 0 || from.pixels.empty() || to.pixels.empty()) return;
    if (&from == &to && ty > s.y) for (int y = s.height; y-- > 0;) line(y);
    else for (int y = 0; y < s.height; y++) line(y);
  }
  static void fill(Picture& p, Rect r, uint32_t colour) {
    r = clip(r, p.width, p.height);
    if (r.width) for (int y = r.y; y < r.y + r.height; y++) std::fill_n(&p.pixels[size_t(y) * size_t(p.width) + size_t(r.x)], r.width, colour);
  }
  void compose(const Window& w, int x, int y, Rect limits) {
    limits = [&] {
      int right = std::min(limits.x + limits.width, x + w.width), bottom = std::min(limits.y + limits.height, y + w.height);
      Rect r{std::max(limits.x, x), std::max(limits.y, y), 0, 0};
      r.width = std::max(right - r.x, 0); r.height = std::max(bottom - r.y, 0);
      return r;
    }();
    if (!limits.width || !limits.height) return;
    if (!w.pixels.empty())
      for (int line = limits.y; line < limits.y + limits.height; line++)
        memcpy(&frame[size_t(line) * size_t(root->width) + size_t(limits.x)], &w.pixels[size_t(line - y) * size_t(w.width) + size_t(limits.x - x)], size_t(limits.width) * 4);
    for (const Window* c : w.children) if (c->mapped) compose(*c, x + c->x, y + c->y, limits);
  }
  // The part of the screen that is shown: the main window, or everything as long as there is none.
  Rect view() const {
    Rect all{0, 0, root->width, root->height};
    if (!shown) return all;
    Rect v = clip({shown->x, shown->y, shown->width, shown->height}, all.width, all.height);
    return v.width && v.height ? v : all;
  }
  void describe(const Window& w, int depth) {
    fprintf(stderr, "x11: %*swindow 0x%x %dx%d at %d,%d depth %d%s%s%s\n", depth * 2, "", w.id, w.width, w.height, w.x, w.y, w.depth, w.mapped ? "" : " hidden", w.inputOnly ? " input" : "",
            w.pixels.empty() ? " empty" : std::all_of(w.pixels.begin(), w.pixels.end(), [](uint32_t p) { return !(p & 0xffffff); }) ? " black" : " drawn");
    for (const Window* c : w.children) describe(*c, depth + 1);
  }
  void show() {
    const Rect v = view();
    if (trace) describe(*root, 0);
    // Usually one window covers everything.
    for (size_t i = root->children.size(); i-- > 0;) {
      const Window& w = *root->children[i];
      if (!w.mapped || w.inputOnly) continue;
      if (w.x != v.x || w.y != v.y || w.width != v.width || w.height != v.height || w.pixels.empty() || std::any_of(w.children.begin(), w.children.end(), [](Window* c) { return c->mapped; })) break;
      return screen.show(w.pixels.data(), w.width, w.height, w.width);
    }
    frame.assign(size_t(root->width) * size_t(root->height), 0);
    compose(*root, 0, 0, v);
    screen.show(&frame[size_t(v.y) * size_t(root->width) + size_t(v.x)], v.width, v.height, root->width);
  }

  // ---- requests

  void setAttributes(Client& c, Window& w, uint32_t mask, Reader& r) {
    for (int bit = 0; bit < 15; bit++) {
      if (!(mask >> bit & 1)) continue;
      uint32_t v = r.u32();
      if (bit == 1) w.background = v;
      if (bit == 9) w.overrideRedirect = v & 1;
      if (bit == 11) { if (v) w.masks[&c] = v; else w.masks.erase(&c); }
    }
  }

  // Returns the size of the request, 0: more has to arrive first.
  size_t request(Client& c, size_t at) {
    size_t left = c.in.size() - at;
    if (left < 4) return 0;
    const uint8_t* p = &c.in[at];
    uint16_t words;
    memcpy(&words, p + 2, 2);
    size_t size = size_t(words) * 4, head = 4;
    if (!words) {
      if (!c.bigRequests) { c.gone = true; return 0; }
      uint32_t big;
      if (left < 8) return 0;
      memcpy(&big, p + 4, 4);
      size = size_t(big) * 4;
      head = 8;
    }
    if (size < head || size > kBiggest) { c.gone = true; return 0; }
    if (left < size) { c.in.reserve(at + size + 4096); return 0; }
    c.sequence++;
    if (trace) fprintf(stderr, "x11: request %d, %zu bytes\n", p[0], size);
    handle(c, p[0], p[1], {p + head, p + size});
    return size;
  }

  void handle(Client& c, uint8_t opcode, uint8_t data, Reader r) {
    // Most requests start with a window that has to exist.
    static constexpr uint8_t kOnWindow[] = {2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 15, 18, 19, 20, 21, 26, 31, 38, 61};
    Window* w = nullptr;
    if (std::find(std::begin(kOnWindow), std::end(kOnWindow), opcode) != std::end(kOnWindow)) {
      uint32_t id = r.u32();
      if (!(w = find(id))) return error(c, BadWindow, id, opcode);
    }
    switch (opcode) {
      case 1: {  // CreateWindow
        uint32_t id = r.u32(), parentId = r.u32();
        Window* parent = find(parentId);
        if (!parent) return error(c, BadWindow, parentId, opcode);
        if (find(id)) return error(c, BadValue, id, opcode);
        if (trace) fprintf(stderr, "x11: new window 0x%x in 0x%x\n", id, parentId);
        Window& n = add(id, parent);
        n.x = r.s16(); n.y = r.s16(); n.width = std::max<int>(r.u16(), 1); n.height = std::max<int>(r.u16(), 1); n.border = r.u16();
        n.inputOnly = r.u16() == 2;
        uint32_t visual = r.u32(), mask = r.u32();
        n.depth = data ? data : parent->depth;
        n.visual = visual ? visual : parent->visual;
        return setAttributes(c, n, mask, r);
      }
      case 2: { uint32_t mask = r.u32(); return setAttributes(c, *w, mask, r); }
      case 3: {  // GetWindowAttributes
        uint32_t all = 0;
        for (auto& [who, mask] : w->masks) all |= mask;
        return reply(c, 0, Message().u32(w->visual).u16(w->inputOnly ? 2 : 1).u8(0).u8(1).u32(~0u).u32(0).u8(0).u8(1).u8(visible(w) ? 2 : w->mapped).u8(w->overrideRedirect).u32(kColormap).u32(all).u32(w->masks.count(&c) ? w->masks[&c] : 0).u16(0).u16(0));
      }
      case 4: return destroy(w->id);
      case 5: while (!w->children.empty()) destroy(w->children.back()->id); return;
      case 7: {  // ReparentWindow
        Window* parent = find(r.u32());
        for (Window* p = parent; p; p = p->parent) if (p == w) parent = nullptr;
        if (!parent || w == root) return error(c, BadMatch, w->id, opcode);
        bool mapped = w->mapped;
        unmap(*w);
        std::erase(w->parent->children, w);
        w->parent = parent;
        parent->children.push_back(w);
        w->x = r.s16(); w->y = r.s16();
        tellStructure(*w, ReparentNotify, Message().u32(parent->id).u16(w->x).u16(w->y).u8(w->overrideRedirect).zeros(3));
        if (mapped) map(*w);
        return;
      }
      case 8: return map(*w);
      case 9: for (Window* child : std::vector(w->children)) map(*child); return;
      case 10: return unmap(*w);
      case 11: for (Window* child : std::vector(w->children)) unmap(*child); return;
      case 12: {  // ConfigureWindow
        uint16_t mask = r.u16();
        r.skip(2);
        Rect to{w->x, w->y, w->width, w->height};
        for (int bit = 0; bit < 7; bit++) {
          if (!(mask >> bit & 1)) continue;
          uint32_t v = r.u32();
          if (bit == 0) to.x = int16_t(v);
          if (bit == 1) to.y = int16_t(v);
          if (bit == 2) to.width = std::max<int>(uint16_t(v), 1);
          if (bit == 3) to.height = std::max<int>(uint16_t(v), 1);
          if (bit == 4) w->border = uint16_t(v);
          if (bit == 6 && v == 0) raise(*w);
        }
        return w == root ? void() : configure(*w, to);
      }
      case 14: {  // GetGeometry
        uint32_t id = r.u32();
        if (Window* o = find(id)) return reply(c, o->depth, Message().u32(kRoot).u16(o->x).u16(o->y).u16(o->width).u16(o->height).u16(o->border));
        if (Picture* p = drawable(id)) return reply(c, p->depth, Message().u32(kRoot).u16(0).u16(0).u16(p->width).u16(p->height).u16(0));
        return error(c, BadDrawable, id, opcode);
      }
      case 15: {  // QueryTree
        Message m;
        m.u32(kRoot).u32(w->parent ? w->parent->id : 0).u16(int(w->children.size())).zeros(14);
        for (Window* child : w->children) m.u32(child->id);
        return reply(c, 0, std::move(m));
      }
      case 16: {  // InternAtom
        size_t n = r.u16();
        r.skip(2);
        return reply(c, 0, Message().u32(atom({reinterpret_cast<const char*>(r.at), std::min(n, r.left())}, !data)));
      }
      case 17: {  // GetAtomName
        uint32_t a = r.u32();
        if (!a || a >= names.size()) return error(c, BadAtom, a, opcode);
        return reply(c, 0, Message().u16(int(names[a].size())).zeros(22).data(names[a].data(), names[a].size()));
      }
      case 18: {  // ChangeProperty
        uint32_t property = r.u32(), type = r.u32();
        uint8_t format = r.u8();
        r.skip(3);
        if (format != 8 && format != 16 && format != 32) return error(c, BadValue, format, opcode);
        size_t bytes = std::min(size_t(r.u32()) * (format / 8), r.left());
        Property& p = w->properties[property];
        if (data == 0 || p.data.empty()) p = {type, format, {r.at, r.at + bytes}};
        else p.data.insert(data == 1 ? p.data.begin() : p.data.end(), r.at, r.at + bytes);
        return tellProperty(*w, property, false);
      }
      case 19: { uint32_t property = r.u32(); if (w->properties.erase(property)) tellProperty(*w, property, true); return; }
      case 20: {  // GetProperty
        uint32_t property = r.u32(), type = r.u32();
        size_t from = size_t(r.u32()) * 4, count = size_t(r.u32()) * 4;
        auto it = w->properties.find(property);
        if (it == w->properties.end()) return reply(c, 0, Message().u32(0).u32(0).u32(0));
        Property& p = it->second;
        if (type && type != p.type) return reply(c, p.format, Message().u32(p.type).u32(p.data.size()).u32(0));
        if (from > p.data.size()) return error(c, BadValue, uint32_t(from / 4), opcode);
        count = std::min(count, p.data.size() - from);
        size_t after = p.data.size() - from - count;
        reply(c, p.format, Message().u32(p.type).u32(after).u32(count / (p.format / 8u)).zeros(12).data(p.data.data() + from, count));
        if (data && !after) { w->properties.erase(it); tellProperty(*w, property, true); }
        return;
      }
      case 21: {  // ListProperties
        Message m;
        m.u16(int(w->properties.size())).zeros(22);
        for (auto& [property, value] : w->properties) m.u32(property);
        return reply(c, 0, std::move(m));
      }
      case 22: {  // SetSelectionOwner
        uint32_t owner = r.u32(), selection = r.u32();
        if (auto old = selections.find(selection); old != selections.end() && old->second.second != &c) event(*old->second.second, SelectionClear, 0, Message().u32(now()).u32(old->second.first).u32(selection));
        if (find(owner)) selections[selection] = {owner, &c};
        else selections.erase(selection);
        return;
      }
      case 23: { auto s = selections.find(r.u32()); return reply(c, 0, Message().u32(s == selections.end() ? 0 : s->second.first)); }
      case 24: {  // ConvertSelection
        uint32_t requestor = r.u32(), selection = r.u32(), target = r.u32(), property = r.u32(), time = r.u32();
        if (auto s = selections.find(selection); s != selections.end()) return event(*s->second.second, 30 /* SelectionRequest */, 0, Message().u32(time).u32(s->second.first).u32(requestor).u32(selection).u32(target).u32(property));
        return event(c, SelectionNotify, 0, Message().u32(time).u32(requestor).u32(selection).u32(target).u32(0));
      }
      case 25: {  // SendEvent
        uint32_t to = r.u32(), mask = r.u32();
        uint8_t type = r.u8() & 0x7f, detail = r.u8();
        r.skip(2);
        Message m;
        m.data(r.at, std::min<size_t>(r.left(), 28));
        if (to == kRoot && type == ClientMessage) return ask(m);
        Window* target = to == 0 ? under : to == 1 ? focus : find(to);
        if (!target) return error(c, BadWindow, to, opcode);
        if (mask) tell(*target, mask, type | 0x80, detail, m);
        else for (auto& o : clients) if (target->id - o->ids < kIdsPerClient) event(*o, type | 0x80, detail, m);
        return;
      }
      case 26:  // GrabPointer
        if (grab.client != &c || grab.implicit) unanswered = kNever;
        grab.window = w; grab.client = &c; grab.mask = r.u16(); grab.ownerEvents = data; grab.implicit = false;
        return reply(c, 0, {});
      case 27: if (grab.client == &c) { grab = {}; looksAround(); cross(); } return;
      case 31: return reply(c, 0, {});  // GrabKeyboard: the focus has it anyway
      case 38: {  // QueryPointer
        int x = 0, y = 0;
        toRoot(w, x, y);
        return reply(c, 1, Message().u32(kRoot).u32(under && under != w ? under->id : 0).u16(pointerX).u16(pointerY).u16(pointerX - x).u16(pointerY - y).u16(state));
      }
      case 40: {  // TranslateCoordinates
        Window *from = find(r.u32()), *to = find(r.u32());
        if (!from || !to) return error(c, BadWindow, 0, opcode);
        int x = r.s16(), y = r.s16(), tx = 0, ty = 0;
        toRoot(from, x, y);
        toRoot(to, tx, ty);
        Window* there = at(x, y);
        return reply(c, 1, Message().u32(there != to && there->parent == to ? there->id : 0).u16(x - tx).u16(y - ty));
      }
      case 41: {  // WarpPointer
        r.skip(4);
        Window* to = find(r.u32());
        r.skip(8);
        int x = r.s16(), y = r.s16();
        if (to) toRoot(to, x, y);
        else { x += pointerX; y += pointerY; }
        if (grab.client == &c && !grab.implicit) unanswered = 0;
        looksAround();
        return move(x, y);
      }
      case 42: { uint32_t id = r.u32(); return setFocus(find(id)); }
      case 43: return reply(c, 0, Message().u32(focus ? focus->id : 1));
      case 44: return reply(c, 0, Message().data(held, sizeof held));
      case 45: {  // OpenFont: the one with letters, and the one with the shapes of pointers, which nobody sees
        const uint32_t id = r.u32();
        const size_t n = r.u16();
        r.skip(2);
        const std::string_view name{reinterpret_cast<const char*>(r.at), std::min(n, r.left())};
        return name == "cursor" || !fontNames(name).empty() ? void() : error(c, BadName, id, opcode);
      }
      case 47: {  // QueryFont: all letters have the same size, so there is no list of them
        Message m;
        fontInfo(m);
        return reply(c, 0, std::move(m.u32(0)));
      }
      case 48: {  // QueryTextExtents
        const int letters = int(r.left() > 4 ? r.left() - 4 : 0) / 2 - (data ? 1 : 0);
        return reply(c, 0, Message().u16(kLetterAscent).u16(kLetterDescent).u16(kLetterAscent).u16(kLetterDescent).u32(uint32_t(std::max(letters, 0) * kLetterWidth)).u32(0).u32(uint32_t(std::max(letters, 0) * kLetterWidth)));
      }
      case 49: case 50: {  // ListFonts, ListFontsWithInfo
        const size_t most = r.u16(), n = r.u16();
        auto names = fontNames({reinterpret_cast<const char*>(r.at), std::min(n, r.left())});
        names.resize(std::min(names.size(), most));
        if (opcode == 49) {
          Message m;
          m.u16(int(names.size())).zeros(22);
          for (auto name : names) m.u8(int(name.size())).bytes.insert(m.bytes.end(), name.begin(), name.end());
          return reply(c, 0, std::move(m.zeros(-m.bytes.size() & 3)));
        }
        for (size_t i = 0; i < names.size(); i++) {
          Message m;
          fontInfo(m);
          reply(c, int(names[i].size()), std::move(m.u32(names.size() - 1 - i).data(names[i].data(), names[i].size())));
        }
        return reply(c, 0, Message().zeros(52));
      }
      case 52: return reply(c, 0, {});
      case 53: {  // CreatePixmap
        uint32_t id = r.u32();
        r.skip(4);
        const int width = r.u16(), height = r.u16();
        pixmaps[id] = {width, height, data, {}};
        return;
      }
      case 54: pixmaps.erase(r.u32()); return;
      case 55: case 56: {  // CreateGC, ChangeGC
        uint32_t id = r.u32();
        if (opcode == 55) { r.skip(4); colours[id] = {}; }
        uint32_t mask = r.u32();
        for (int bit = 0; bit < 4; bit++) if (mask >> bit & 1) { uint32_t v = r.u32(); if (bit == 2) colours[id].front = v; if (bit == 3) colours[id].back = v; }
        return;
      }
      case 60: colours.erase(r.u32()); return;
      case 61: {  // ClearArea
        int x = r.s16(), y = r.s16(), width = r.u16(), height = r.u16();
        if (w->inputOnly || !w->draw()) return;
        fill(*w, {x, y, width ? width : w->width - x, height ? height : w->height - y}, w->background);
        change();
        if (data) expose(*w);
        return;
      }
      case 62: {  // CopyArea
        uint32_t fromId = r.u32(), toId = r.u32();
        Picture *from = drawable(fromId), *to = drawable(toId);
        if (!from || !to) return error(c, BadDrawable, from ? toId : fromId, opcode);
        r.skip(4);
        int fx = r.s16(), fy = r.s16(), tx = r.s16(), ty = r.s16(), width = r.u16(), height = r.u16();
        if (from->draw() && to->draw()) copy(*from, fx, fy, *to, tx, ty, width, height);
        drew(c, toId);
        return event(c, NoExposure, 0, Message().u32(toId).u16(0).u8(opcode));
      }
      case 70: {  // PolyFillRectangle
        uint32_t id = r.u32(), colour = colours[r.u32()].front;
        Picture* p = drawable(id);
        if (!p) return error(c, BadDrawable, id, opcode);
        if (!p->draw()) return;
        while (r.left() >= 8) { int x = r.s16(), y = r.s16(), width = r.u16(), height = r.u16(); fill(*p, {x, y, width, height}, colour); }
        drew(c, id);
        return;
      }
      case 72: {  // PutImage
        uint32_t id = r.u32();
        Picture* p = drawable(id);
        if (!p) return error(c, BadDrawable, id, opcode);
        r.skip(4);
        int width = r.u16(), height = r.u16(), x = r.s16(), y = r.s16();
        r.skip(4);
        if (trace) fprintf(stderr, "x11: picture for 0x%x, %dx%d at %d,%d, form %d\n", id, width, height, x, y, data);
        if (data != 2 || !p->draw()) return;  // pictures of cursors are not needed
        if (r.left() < size_t(width) * size_t(height) * 4) return error(c, BadLength, 0, opcode);
        put(*p, r.at, size_t(width) * 4, {x, y, width, height});
        drew(c, id, y + height < p->height && 24 + size_t(width) * 4 * size_t(height + 1) > kLongestRequest);
        return;
      }
      case 73: {  // GetImage
        uint32_t id = r.u32();
        Picture* p = drawable(id);
        int x = r.s16(), y = r.s16(), width = r.u16(), height = r.u16();
        if (!p || !p->draw()) return error(c, BadDrawable, id, opcode);
        if (x < 0 || y < 0 || x + width > p->width || y + height > p->height) return error(c, BadMatch, id, opcode);
        Message m;
        m.u32(kVisual24).zeros(20);
        for (int line = y; line < y + height; line++) m.data(&p->pixels[size_t(line) * size_t(p->width) + size_t(x)], size_t(width) * 4);
        return reply(c, p->depth, std::move(m));
      }
      case 83: return reply(c, 0, Message().u16(1).zeros(22).u32(kColormap));
      case 84: {  // AllocColor
        r.skip(4);
        int red = r.u16(), green = r.u16(), blue = r.u16();
        return reply(c, 0, Message().u16(red).u16(green).u16(blue).u16(0).u32((red >> 8) << 16 | (green >> 8) << 8 | blue >> 8));
      }
      case 85: case 92: {  // AllocNamedColor, LookupColor
        r.skip(4);
        const size_t n = r.u16();
        r.skip(2);
        uint32_t v;
        if (!colour({reinterpret_cast<const char*>(r.at), std::min(n, r.left())}, v)) return error(c, BadName, 0, opcode);
        Message m;
        if (opcode == 85) m.u32(v);
        for (int twice = 0; twice < 2; twice++) for (int shift : {16, 8, 0}) m.u16(int(v >> shift & 255) * 257);
        return reply(c, 0, std::move(m));
      }
      case 91: {  // QueryColors
        r.skip(4);
        Message m;
        m.u16(int(r.left() / 4)).zeros(22);
        while (r.left() >= 4) { uint32_t v = r.u32(); m.u16(int(v >> 16 & 255) * 257).u16(int(v >> 8 & 255) * 257).u16(int(v & 255) * 257).u16(0); }
        return reply(c, 0, std::move(m));
      }
      case 97: { r.skip(4); int width = r.u16(), height = r.u16(); return reply(c, 0, Message().u16(width).u16(height)); }
      case 98: {  // QueryExtension
        size_t n = r.u16();
        r.skip(2);
        std::string_view name{reinterpret_cast<const char*>(r.at), std::min(n, r.left())};
        if (trace) fprintf(stderr, "x11: asked for extension %.*s\n", int(name.size()), name.data());
        if (name == "BIG-REQUESTS") return reply(c, 0, Message().u8(1).u8(kBigRequests).u8(0).u8(0));
        if (name == "MIT-SHM" && c.findMemory) return reply(c, 0, Message().u8(1).u8(kSharedMemory).u8(kShmCompletion).u8(kBadSegment));
        if (name == "RANDR") return reply(c, 0, Message().u8(1).u8(kDisplays).u8(kDisplayEvents).u8(kDisplayErrors));
        if (name == "GLX" && c.outside) return reply(c, 0, Message().u8(1).u8(kGl).u8(kGlEvents).u8(kGlErrors));
        return reply(c, 0, Message().u8(0).u8(0).u8(0).u8(0));
      }
      case 99: { static constexpr char kName[] = "\14BIG-REQUESTS"; return reply(c, 1, Message().zeros(24).data(kName, sizeof kName - 1)); }
      case 101: {  // GetKeyboardMapping
        int first = r.u8(), count = r.u8();
        Message m;
        m.zeros(24);
        for (int k = first; k < first + count; k++) m.u32(k < 256 ? keys.of[k][0] : 0).u32(k < 256 ? keys.of[k][1] : 0);
        return reply(c, 2, std::move(m));
      }
      case 103: { Message m; m.u32(0).u8(0).u8(50).u16(400).u16(100).u16(0); m.bytes.resize(m.bytes.size() + 32, 0xff); return reply(c, 1, std::move(m)); }
      case 106: return reply(c, 0, Message().u16(2).u16(1).u16(4));
      case 108: return reply(c, 0, Message().u16(0).u16(0).u8(0).u8(0));
      case 116: case 118: return reply(c, 0, {});
      case 117: { static constexpr uint8_t kButtons[] = {1, 2, 3, 4, 5}; return reply(c, 5, Message().zeros(24).data(kButtons, 5)); }
      case 119: {  // GetModifierMapping
        uint8_t map[8][2] = {};
        for (auto& k : kModifiers) { auto& m = map[__builtin_ctz(k.modifier)]; m[m[0] ? 1 : 0] = uint8_t(k.key + 8); }
        return reply(c, 2, Message().zeros(24).data(map, sizeof map));
      }
      case 74: case 75: case 76: case 77: {  // PolyText8, PolyText16, ImageText8, ImageText16
        Picture* p = drawable(r.u32());
        const Colours& to = colours[r.u32()];
        int x = r.s16();
        const int y = r.s16(), bytes = opcode & 1 ? 2 : 1;
        if (!p || !p->draw()) return;
        std::string all;
        auto write = [&](size_t n) {
          std::string text;
          for (; n && r.left() >= size_t(bytes); n--) { const int high = bytes == 2 ? r.u8() : 0, low = r.u8(); text += high || low < 0x20 || low > 0x7e ? '?' : char(low); }
          if (opcode >= 76) fill(*p, {x, y - kLetterAscent, int(text.size()) * kLetterWidth, kLetterAscent + kLetterDescent}, to.back);
          for (char letter : text) { put(*p, letter, x, y, to.front); x += kLetterWidth; }
          all += text;
        };
        if (opcode >= 76) write(size_t(data));
        else while (r.left() >= 2) {
          const size_t n = r.u8();
          if (n == 255) { r.skip(4); continue; }  // another font
          x += int8_t(r.u8());
          write(n);
        }
        if (!c.outside && all.size() > 2 && said.size() < 100 && said.insert(all).second) fprintf(stderr, "monarch: a window of the game says: %s\n", all.c_str());
        return change();
      }
      case kGl: return openGl(c, data, r);
      case kDisplays: return displays(c, data);
      case kSharedMemory: return shareMemory(c, data, r);
      case kBigRequests: c.bigRequests = true; return reply(c, 0, Message().u32(kBiggest >> 2));
      // Without effect here: access control, colour maps, cursors, clipping, drawing lines and text, the bell.
      case 6: case 13: case 28: case 29: case 30: case 32: case 33: case 34: case 35: case 36: case 37: case 46: case 51: case 57: case 58: case 59: case 63: case 64: case 65: case 66: case 67: case 68: case 69: case 71:
      case 78: case 79: case 80: case 81: case 82: case 88: case 89: case 90: case 93: case 94: case 95: case 96: case 100: case 102: case 104: case 105: case 107: case 109: case 111:
      case 112: case 113: case 114: case 115: case 127: return;
      default:
        fprintf(stderr, "monarch: X11 request %d is not supported\n", opcode);
        return error(c, BadImplementation, 0, opcode);
    }
  }

  // Lines of `from`, `stride` bytes apart, become the part `to` of the picture.
  static void put(Picture& p, const uint8_t* from, size_t stride, Rect to) {
    const Rect inside = clip(to, p.width, p.height);
    if (inside.width) for (int y = inside.y; y < inside.y + inside.height; y++)
      memcpy(&p.pixels[size_t(y) * size_t(p.width) + size_t(inside.x)], from + size_t(y - to.y) * stride + size_t(inside.x - to.x) * 4, size_t(inside.width) * 4);
  }

  static bool colour(std::string_view name, uint32_t& value) {
    static constexpr struct { std::string_view name; uint32_t value; } kNames[] = {{"black", 0}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0xff00}, {"blue", 0xff},
        {"yellow", 0xffff00}, {"cyan", 0xffff}, {"magenta", 0xff00ff}, {"gray", 0xbebebe}, {"grey", 0xbebebe}};
    for (auto& k : kNames) if (std::equal(name.begin(), name.end(), k.name.begin(), k.name.end(), [](char a, char b) { return (a | 32) == b; })) return value = k.value, true;
    return false;
  }

  // ---- letters

  // The names of the font that fit, with * for any text and ? for any character.
  static std::vector<std::string_view> fontNames(std::string_view pattern) {
    static constexpr std::string_view kNames[] = {"-misc-fixed-medium-r-normal--20-200-75-75-c-100-iso8859-1", "-misc-fixed-medium-r-normal--20-200-75-75-c-100-iso10646-1", "fixed"};
    auto same = [](char a, char b) { return a == '?' || (a >= 'A' && a <= 'Z' ? a | 32 : a) == b; };
    std::vector<std::string_view> fitting;
    for (auto name : kNames) {
      size_t p = 0, n = 0, star = pattern.npos, from = 0;
      while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == '*') star = p++, from = n;
        else if (p < pattern.size() && same(pattern[p], name[n])) p++, n++;
        else if (star != pattern.npos) p = star + 1, n = ++from;
        else break;
      }
      while (p < pattern.size() && pattern[p] == '*') p++;
      if (n == name.size() && p == pattern.size()) fitting.push_back(name);
    }
    if (!fitting.empty() || pattern.empty() || pattern[0] != '-') return fitting;
    // Programs ask for a size or a style that is not there. One font for all is better than an error window without text.
    for (size_t i = 0; i < 2; i++) if (pattern.size() > 2 && (pattern.back() == '*' || std::equal(pattern.end() - 2, pattern.end(), kNames[i].end() - 2, same)) && (pattern.find("10646") != pattern.npos) == (i == 1)) fitting.push_back(kNames[i]);
    return fitting;
  }

  static void fontInfo(Message& m) {
    for (int bounds = 0; bounds < 2; bounds++) m.u16(0).u16(kLetterWidth).u16(kLetterWidth).u16(kLetterAscent).u16(kLetterDescent).u16(0).u32(0);
    m.u16(0x20).u16(0x7e).u16('?').u16(0).u8(0).u8(0).u8(0).u8(1).u16(kLetterAscent).u16(kLetterDescent);
  }

  static void put(Picture& p, char letter, int x, int y, uint32_t colour) {
    const auto& rows = kLetters[letter - 0x20];
    for (int down = 0; down < kLetterAscent + kLetterDescent; down++) for (int across = 0; across < kLetterWidth; across++) {
      const int px = x + across, py = y - kLetterAscent + down;
      if (rows[down] >> across & 1 && px >= 0 && py >= 0 && px < p.width && py < p.height) p.pixels[size_t(py) * size_t(p.width) + size_t(px)] = colour;
    }
  }

  // The extension RANDR: one display with one size.
  void displays(Client& c, int minor) {
    const int width = root->width, height = root->height, widthMm = width * 254 / 960, heightMm = height * 254 / 960;
    constexpr uint32_t kTime = 1;
    static constexpr std::string_view kName = "Monarch", kModeName = "native";
    switch (minor) {
      case 0: return reply(c, 0, Message().u32(1).u32(5));
      case 4: case 7: case 12: case 13: case 14: case 17: case 18: case 19: case 24: case 26: case 30: return;  // nothing changes, so there are no events either
      case 2: return reply(c, 0, Message().u32(kTime).u32(kTime).u32(kRoot).u16(0));  // SetScreenConfig
      case 21: case 29: return reply(c, 0, Message().u32(kTime));                     // SetCrtcConfig, SetPanning: the only mode is on already
      case 11: return error(c, BadName, 0, kDisplays, minor);                         // QueryOutputProperty: there are none
      case 5: {  // GetScreenInfo
        Message m;
        m.u32(kRoot).u32(kTime).u32(kTime).u16(1).u16(0).u16(1).u16(60).u16(2).u16(0);
        return reply(c, 1, std::move(m.u16(width).u16(height).u16(widthMm).u16(heightMm).u16(1).u16(60)));
      }
      case 6: return reply(c, 0, Message().u16(width).u16(height).u16(width).u16(height).u32(uint32_t(widthMm)).u32(uint32_t(heightMm)));
      case 8: case 25: {  // GetScreenResources, GetScreenResourcesCurrent
        Message m;
        m.u32(kTime).u32(kTime).u16(1).u16(1).u16(1).u16(int(kModeName.size())).zeros(8).u32(kCrtc).u32(kOutput);
        m.u32(kMode).u16(width).u16(height).u32(uint32_t(width) * uint32_t(height) * 60).u16(width).u16(width).u16(width).u16(0).u16(height).u16(height).u16(height).u16(int(kModeName.size())).u32(0);
        return reply(c, 0, std::move(m.data(kModeName.data(), kModeName.size())));
      }
      case 9: {  // GetOutputInfo
        Message m;
        m.u32(kTime).u32(kCrtc).u32(uint32_t(widthMm)).u32(uint32_t(heightMm)).u8(0).u8(0).u16(1).u16(1).u16(1).u16(0).u16(int(kName.size()));
        return reply(c, 0, std::move(m.u32(kCrtc).u32(kMode).data(kName.data(), kName.size())));
      }
      case 10: return reply(c, 0, {});
      case 15: return reply(c, 0, {});
      case 20: return reply(c, 0, Message().u32(kTime).u16(0).u16(0).u16(width).u16(height).u32(kMode).u16(1).u16(1).u16(1).u16(1).u32(kOutput).u32(kOutput));
      case 22: return reply(c, 0, Message().u16(0));
      case 23: return reply(c, 0, Message().u16(0));
      case 27: {  // GetCrtcTransform: none
        Message m;
        for (int twice = 0; twice < 2; twice++) { for (int i = 0; i < 9; i++) m.u32(i % 4 ? 0 : 0x10000); m.u32(twice ? 0 : 1); }
        return reply(c, 0, std::move(m.zeros(8)));
      }
      case 28: return reply(c, 0, Message().u32(kTime).zeros(24));
      case 31: return reply(c, 0, Message().u32(kOutput));
      case 32: return reply(c, 0, Message().u32(kTime));
      case 42: {  // GetMonitors
        Message m;
        m.u32(kTime).u32(1).u32(1).zeros(12).u32(atom(kName)).u8(1).u8(1).u16(1).u16(0).u16(0).u16(width).u16(height).u32(uint32_t(widthMm)).u32(uint32_t(heightMm)).u32(kOutput);
        return reply(c, 0, std::move(m));
      }
      default:
        if (trace) fprintf(stderr, "x11: request %d of RANDR is not supported\n", minor);
        return error(c, BadImplementation, 0, kDisplays, minor);
    }
  }

  // The extension GLX, see glx.h.
  void openGl(Client& c, int minor, Reader& r) {
    auto fail = [&](int code, uint32_t value) { error(c, Error(code), value, kGl, minor); };
    auto pairs = [&](const std::vector<uint32_t>& values) {
      Message m;
      m.u32(values.size() / 2).zeros(20);
      for (uint32_t v : values) m.u32(v);
      reply(c, 0, std::move(m));
    };
    auto text = [&](std::string_view s) {
      Message m;
      m.u32(0).u32(s.size() + 1).zeros(16).data(std::string(s).c_str(), s.size() + 1);
      reply(c, 0, std::move(m));
    };
    static constexpr std::string_view kExtensions = "GLX_ARB_create_context GLX_ARB_create_context_no_error GLX_ARB_create_context_profile GLX_ARB_framebuffer_sRGB GLX_ARB_multisample GLX_EXT_create_context_es_profile GLX_EXT_create_context_es2_profile "
        "GLX_EXT_framebuffer_sRGB GLX_EXT_get_drawable_type GLX_EXT_libglvnd GLX_EXT_no_config_context GLX_EXT_texture_from_pixmap GLX_EXT_visual_info GLX_EXT_visual_rating GLX_MESA_copy_sub_buffer GLX_OML_swap_method GLX_SGI_make_current_read GLX_SGIS_multisample GLX_SGIX_fbconfig GLX_SGIX_pbuffer";
    const auto& configs = glConfigs(kVisual24, kVisual32);
    switch (minor) {
      case 3: { const uint32_t id = r.u32(); glContexts[id] = r.u32(); return; }  // CreateContext, with a visual
      case 24: case 34: { const uint32_t id = r.u32(); glContexts[id] = r.u32(); return; }  // CreateNewContext, CreateContextAttribsARB
      case 4: glContexts.erase(r.u32()); return;
      case 5: case 26: return reply(c, 0, Message().u32(1));  // MakeCurrent, MakeContextCurrent
      case 6: return reply(c, 0, Message().u8(1));            // IsDirect
      case 7: return reply(c, 0, Message().u32(1).u32(4));
      case 14: case 21: {  // GetVisualConfigs, GetFBConfigs
        Message m;
        const size_t each = minor == 14 ? glVisual(configs[0]).size() : glAttributes(configs[0]).size() / 2;
        m.u32(configs.size()).u32(each).zeros(16);
        for (auto& g : configs) for (uint32_t v : minor == 14 ? glVisual(g) : glAttributes(g)) m.u32(v);
        return reply(c, 0, std::move(m));
      }
      case 18: return text(kExtensions);
      case 19: { r.skip(4); const uint32_t what = r.u32(); return text(what == 1 ? "Monarch" : what == 2 ? "1.4" : kExtensions); }
      case 22: case 31: { r.skip(8); const uint32_t window = r.u32(); glDrawables[r.u32()] = window; return; }  // CreatePixmap, CreateWindow
      case 27: { r.skip(8); glDrawables[r.u32()] = 0; return; }
      case 23: case 28: case 32: glDrawables.erase(r.u32()); return;
      case 25: {  // QueryContext
        const uint32_t id = r.u32();
        auto context = glContexts.find(id);
        if (context == glContexts.end()) return fail(kGlErrors, id);
        uint32_t visual = kVisual24;
        for (auto& g : configs) if (g.id == context->second) visual = g.visual;
        return pairs({0x800a, 0, 0x800b, visual, 0x800c, 0, 0x8013, context->second, 0x8011, 0x8014});
      }
      case 29: {  // GetDrawableAttributes
        const uint32_t id = r.u32();
        auto known = glDrawables.find(id);
        Picture* p = drawable(known == glDrawables.end() ? id : known->second);
        if (!p) return fail(kGlErrors + 2, id);
        return pairs({0x801d, uint32_t(p->width), 0x801e, uint32_t(p->height), 0x20d4, 0, 0x20d6, 0x20dc});
      }
      case 11: case 16: case 20: case 30: case 33: case 35: return;  // SwapBuffers, VendorPrivate, ClientInfo, attributes
      default: return fail(BadImplementation, 0);
    }
  }

  // The extension MIT-SHM: pictures lie in memory of the program and only their place is sent.
  void shareMemory(Client& c, int minor, Reader& r) {
    auto fail = [&](Error code, uint32_t value) { error(c, code, value, kSharedMemory, minor); };
    auto find = [&](uint32_t segment, uint64_t offset, uint64_t size) -> uint8_t* {
      auto s = shared.find(segment);
      if (s == shared.end()) return fail(Error(kBadSegment), segment), nullptr;
      if (offset + size > s->second.size) return fail(BadValue, uint32_t(offset)), nullptr;
      return s->second.bytes.get() + offset;
    };
    if (!c.findMemory) return fail(BadImplementation, 0);
    switch (minor) {
      case 0: return reply(c, 0, Message().u16(1).u16(1).u16(0).u16(0).u8(2));
      case 1: {
        uint32_t segment = r.u32(), id = r.u32();
        Shared s;
        s.bytes = c.findMemory(int(id), s.size);
        if (!s.bytes) return fail(BadAccess, id);
        shared[segment] = std::move(s);
        return;
      }
      case 2: shared.erase(r.u32()); return;
      case 3: {  // ShmPutImage
        uint32_t id = r.u32();
        r.skip(4);
        const int wide = r.u16(), high = r.u16(), fromX = r.u16(), fromY = r.u16(), width = r.u16(), height = r.u16(), x = r.s16(), y = r.s16();
        r.skip(1);
        const int format = r.u8(), tellMe = r.u8();
        r.skip(1);
        const uint32_t segment = r.u32(), offset = r.u32();
        Picture* p = drawable(id);
        if (!p) return fail(BadDrawable, id);
        if (fromX + width > wide || fromY + height > high) return fail(BadValue, uint32_t(width));
        const size_t stride = size_t(wide) * 4;
        const uint8_t* from = find(segment, offset, stride * size_t(high));
        if (!from) return;
        if (format == 2 && p->draw()) {
          put(*p, from + size_t(fromY) * stride + size_t(fromX) * 4, stride, {x, y, width, height});
          drew(c, id);
        }
        if (!tellMe) return;
        event(c, kShmCompletion, 0, Message().u32(id).u16(minor).u8(kSharedMemory).u8(0).u32(segment).u32(offset));
        if (std::exchange(c.drawing, false)) c.asks = true;
        return;
      }
      case 4: {  // ShmGetImage
        uint32_t id = r.u32();
        const int x = r.s16(), y = r.s16(), width = r.u16(), height = r.u16();
        r.skip(8);
        const uint32_t segment = r.u32(), offset = r.u32();
        Picture* p = drawable(id);
        if (!p || !p->draw()) return fail(BadDrawable, id);
        if (x < 0 || y < 0 || x + width > p->width || y + height > p->height) return fail(BadMatch, id);
        const size_t stride = size_t(width) * 4;
        uint8_t* to = find(segment, offset, stride * size_t(height));
        if (!to) return;
        for (int line = 0; line < height; line++) memcpy(to + size_t(line) * stride, &p->pixels[size_t(y + line) * size_t(p->width) + size_t(x)], stride);
        return reply(c, p->depth, Message().u32(kVisual24).u32(stride * size_t(height)));
      }
      default: return fail(BadImplementation, 0);  // pictures that stay in shared memory are not offered
    }
  }

  // Messages that programs send to the window manager.
  void ask(const Message& m) {
    Reader r{m.bytes.data(), m.bytes.data() + m.bytes.size()};
    Window* w = find(r.u32());
    uint32_t type = r.u32(), action = r.u32(), first = r.u32(), second = r.u32();
    if (!w) return;
    if (type == netState && (first == netFullscreen || second == netFullscreen)) setFullscreen(*w, action == 2 ? !w->fullscreen : action == 1);
    if (type == netActive && w->mapped) bringUp(*w);
  }
};

Server* g_server = nullptr;
int g_door[2];  // connections of the game, on their way to the server

void takeFromGame(FindMemory memory) {
  for (;;) {
    pid_t from = 0;
    iovec data{&from, sizeof from};
    alignas(cmsghdr) char space[CMSG_SPACE(sizeof(int))];
    msghdr m{};
    m.msg_iov = &data, m.msg_iovlen = 1, m.msg_control = space, m.msg_controllen = sizeof space;
    const ssize_t n = recvmsg(g_door[0], &m, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return;
    cmsghdr* h = CMSG_FIRSTHDR(&m);
    if (!h || h->cmsg_type != SCM_RIGHTS) continue;
    int fd;
    memcpy(&fd, CMSG_DATA(h), sizeof fd);
    g_server->enqueue(nullptr, fd, from == getpid() ? memory : nullptr);  // the memory of a child is not here
  }
}

}  // namespace

void start(Screen& screen, int width, int height, FindMemory memory) {
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, g_door)) return;
  g_server = new Server(screen, width, height);  // lives as long as the process
  std::thread(takeFromGame, memory).detach();
  std::thread([] { g_server->run(); }).detach();
}

// Games show error windows from a child made with fork(). It has a copy of this memory, but the server runs in the parent
// only. So every connection goes through a socket that both have.
int connect() {
  int ends[2];
  if (!g_server || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) return -1;
  pid_t from = getpid();
  iovec data{&from, sizeof from};
  alignas(cmsghdr) char space[CMSG_SPACE(sizeof(int))] = {};
  msghdr m{};
  m.msg_iov = &data, m.msg_iovlen = 1, m.msg_control = space, m.msg_controllen = sizeof space;
  cmsghdr* h = CMSG_FIRSTHDR(&m);
  h->cmsg_level = SOL_SOCKET, h->cmsg_type = SCM_RIGHTS, h->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(h), &ends[0], sizeof(int));
  const bool sent = sendmsg(g_door[1], &m, MSG_NOSIGNAL) == sizeof from;
  close(ends[0]);
  if (sent) return ends[1];
  close(ends[1]);
  return -1;
}

void accept(int socket, FindMemory memory) {
  std::thread([socket, memory] {
    for (;;) {
      const int fd = accept4(socket, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) g_server->enqueue(nullptr, fd, memory, true);
      else if (errno != EINTR && errno != ECONNABORTED && errno != EMFILE) return;
    }
  }).detach();
}

void send(const Input& input) { if (g_server) g_server->enqueue(&input, -1); }
Screen& screen() { return g_server->screen; }
void pictureSize(int& width, int& height) { g_server->pictureSize(width, height); }
bool looksAround() { return g_server && g_server->turnsCamera(); }
void refresh() { if (g_server) g_server->enqueue(nullptr, -1); }
bool windowSize(uint32_t window, int& width, int& height) { return g_server && g_server->size(window, width, height); }

}  // namespace monarch_x11
