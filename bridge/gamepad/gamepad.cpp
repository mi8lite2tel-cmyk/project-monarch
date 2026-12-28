#include "gamepad.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include "../../runtime/internal.h"

namespace monarch_gamepad {
namespace {

constexpr input_id kId{BUS_USB, 0x045e, 0x028e, 0x0110};
constexpr char kName[] = "Microsoft X-Box 360 pad";
constexpr int kKeys[] = {BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR};
struct Axis { int code; input_absinfo info; };

// The program reads events from a socket, which can wait like a device file. Its
// questions about the device (EVIOC...) never reach the kernel: see control().
struct Reader {
  int ours;
  ino_t theirs;
  bool missed;  // did not read for long: it has to ask for the state again
};

std::mutex g_busy;
std::vector<Reader> g_readers;
uint8_t g_pressed[KEY_CNT / 8] = {};
Axis g_axes[] = {{ABS_X, {0, -32768, 32767, 16, 128, 0}}, {ABS_Y, {0, -32768, 32767, 16, 128, 0}}, {ABS_Z, {0, 0, 255, 0, 0, 0}},
                 {ABS_RX, {0, -32768, 32767, 16, 128, 0}}, {ABS_RY, {0, -32768, 32767, 16, 128, 0}}, {ABS_RZ, {0, 0, 255, 0, 0, 0}},
                 {ABS_HAT0X, {0, -1, 1, 0, 0, 0}}, {ABS_HAT0Y, {0, -1, 1, 0, 0, 0}}};

void set(uint8_t* bits, int n) { bits[n / 8] = uint8_t(bits[n / 8] | 1 << n % 8); }

int open(int flags) {
  int ends[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) return -errno;
  if (!(flags & O_CLOEXEC)) fcntl(ends[1], F_SETFD, 0);
  if (flags & O_NONBLOCK) fcntl(ends[1], F_SETFL, O_RDWR | O_NONBLOCK);
  struct stat st;
  fstat(ends[1], &st);
  std::lock_guard lock(g_busy);
  g_readers.push_back({ends[0], st.st_ino, false});
  return ends[1];
}

bool owns(int fd) {
  struct stat st;
  if (fstat(fd, &st) || !S_ISSOCK(st.st_mode)) return false;
  std::lock_guard lock(g_busy);
  return std::any_of(g_readers.begin(), g_readers.end(), [&](const Reader& r) { return r.theirs == st.st_ino; });
}

int64_t control(uint32_t request, void* out) {
  const uint32_t number = _IOC_NR(request);
  const size_t size = _IOC_SIZE(request);
  auto answer = [&](const void* from, size_t bytes) {
    bytes = std::min(bytes, size);
    memcpy(out, from, bytes);
    return int64_t(bytes);
  };
  std::lock_guard lock(g_busy);
  if (_IOC_DIR(request) == _IOC_READ) {
    uint8_t bits[KEY_CNT / 8] = {};
    if (number == _IOC_NR(EVIOCGVERSION)) { const int version = EV_VERSION; return answer(&version, sizeof version), 0; }
    if (number == _IOC_NR(EVIOCGID)) return answer(&kId, sizeof kId), 0;
    if (number == _IOC_NR(EVIOCGNAME(0))) return answer(kName, sizeof kName);
    if (number == _IOC_NR(EVIOCGKEY(0))) return answer(g_pressed, sizeof g_pressed);
    if (number == _IOC_NR(EVIOCGPROP(0)) || number == _IOC_NR(EVIOCGLED(0)) || number == _IOC_NR(EVIOCGSND(0)) || number == _IOC_NR(EVIOCGSW(0))) return answer(bits, 8);
    if (number >= _IOC_NR(EVIOCGBIT(0, 0)) && number < _IOC_NR(EVIOCGBIT(EV_CNT, 0))) {
      switch (number - _IOC_NR(EVIOCGBIT(0, 0))) {
        case 0: for (int type : {EV_SYN, EV_KEY, EV_ABS}) set(bits, type); return answer(bits, 8);
        case EV_KEY: for (int k : kKeys) set(bits, k); return answer(bits, sizeof bits);
        case EV_ABS: for (auto& a : g_axes) set(bits, a.code); return answer(bits, 8);
        default: return answer(bits, 8);
      }
    }
    for (auto& a : g_axes) if (number == _IOC_NR(EVIOCGABS(a.code))) return answer(&a.info, sizeof a.info), 0;
  }
  if (request == EVIOCGRAB || request == EVIOCSCLOCKID) return 0;
  return -EINVAL;
}

const monarch_runtime::Device kDevice{kPath, makedev(13, 64 + 31), open, owns, control};

}  // namespace

void plugIn() { monarch_runtime::g_gamepad = &kDevice; }

void send(const Change* changes, int count) {
  std::vector<input_event> events;
  auto add = [&](int type, int code, int value) {
    input_event e{};
    gettimeofday(&e.time, nullptr);
    e.type = uint16_t(type), e.code = uint16_t(code), e.value = value;
    events.push_back(e);
  };
  std::lock_guard lock(g_busy);
  for (const Change* c = changes; c < changes + count; c++) {
    if (std::find(std::begin(kKeys), std::end(kKeys), c->code) != std::end(kKeys)) {
      uint8_t& byte = g_pressed[c->code / 8];
      const uint8_t bit = uint8_t(1 << c->code % 8);
      if (!!(byte & bit) == !!c->value) continue;
      byte ^= bit;
      add(EV_KEY, c->code, !!c->value);
    }
    for (auto& a : g_axes) {
      const int value = std::clamp(c->value, a.info.minimum, a.info.maximum);
      if (a.code != c->code || a.info.value == value) continue;
      a.info.value = value;
      add(EV_ABS, a.code, value);
    }
  }
  if (events.empty()) return;
  add(EV_SYN, SYN_REPORT, 0);
  std::erase_if(g_readers, [&](Reader& r) {
    char ignored[256];  // lights and rumble that the program asks for
    while (recv(r.ours, ignored, sizeof ignored, MSG_DONTWAIT) > 0) {}
    auto write = [&](const input_event* e, size_t n) { return ::send(r.ours, e, n * sizeof *e, MSG_DONTWAIT | MSG_NOSIGNAL) == ssize_t(n * sizeof *e); };
    input_event lost[2] = {events.back(), events.back()};
    lost[0].code = SYN_DROPPED;
    if (r.missed) r.missed = !write(lost, 2);
    else r.missed = !write(events.data(), events.size());
    if (!r.missed || errno == EAGAIN) return false;
    close(r.ours);
    return true;
  });
}

}  // namespace monarch_gamepad
