// Four clients send the X server random requests, most of them nearly right, and share their
// windows and pictures with each other. The server is built with AddressSanitizer and UBSan:
// whatever a client sends, it must not touch memory that is not its own.
// Usage: x11-fuzz [seed] [seconds]
#include "../../bridge/x11/server.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

struct Film final : monarch_x11::Screen {
  std::atomic<uint64_t> sum = 0;
  std::atomic<long> pictures = 0;
  void show(const uint32_t* pixels, int width, int height, int stride) override {  // reads them all
    uint64_t all = 0;
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) all += pixels[y * stride + x];
    sum += all, ++pictures;
  }
  uint32_t nativeNumber() override { return 0; }
  Native nativeWindow(std::chrono::nanoseconds) override { return {}; }
};

std::shared_ptr<uint8_t> sharedMemory(int id, size_t& size) {
  if (unsigned(id) > 5) return nullptr;
  size = 4096u * unsigned(id * 30 + 1);
  return {new uint8_t[size](), std::default_delete<uint8_t[]>()};
}

struct Fuzzer {
  sockaddr_un at{AF_UNIX, {}};
  Clock::time_point end;
  std::atomic<uint32_t> shared[64] = {};  // names that all clients use
  std::atomic<long> sent = 0;

  struct Client {
    Fuzzer& all;
    std::mt19937 random;
    int socket = -1;
    uint32_t names = 0, root = 0;
    std::vector<uint8_t> out;

    uint32_t below(uint32_t n) { return uint32_t(random() % n); }
    uint32_t name() {
      switch (below(12)) {
        case 0: return root;
        case 1: return all.shared[below(64)];
        case 2: return below(3);
        default: return names + below(12);
      }
    }
    uint32_t length() { return below(below(30) ? 900 : 65536); }
    void put8(uint32_t v) { out.push_back(uint8_t(v)); }
    void put16(uint32_t v) { put8(v), put8(v >> 8); }
    void put32(uint32_t v) { put16(v), put16(v >> 16); }
    void lengths(int n) { while (n-- > 0) put16(length()); }

    bool readAll(uint8_t* p, size_t n) {
      for (size_t got = 0; got < n;) {
        const ssize_t more = read(socket, p + got, n - got);
        if (more <= 0) return false;
        got += size_t(more);
      }
      return true;
    }

    bool connect() {
      socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
      if (::connect(socket, reinterpret_cast<sockaddr*>(&all.at), sizeof all.at)) return false;
      const uint8_t hello[12] = {'l', 0, 11};
      uint8_t head[8];
      if (write(socket, hello, 12) != 12 || !readAll(head, 8)) return false;
      std::vector<uint8_t> rest(size_t(head[6] | head[7] << 8) * 4);
      if (rest.size() < 40 || !readAll(rest.data(), rest.size())) return false;
      uint16_t vendor;
      memcpy(&names, &rest[4], 4), memcpy(&vendor, &rest[16], 2);
      memcpy(&root, &rest[32 + ((vendor + 3u) & ~3u) + rest[21] * 8u], 4);
      fcntl(socket, F_SETFL, O_NONBLOCK);
      return true;
    }

    void request() {
      static constexpr uint8_t kCodes[] = {
          1, 1, 1, 2, 3, 4, 5, 7, 8, 8, 8, 9, 10, 11, 12, 12, 12, 14, 15, 16, 17, 18, 18, 18, 19, 20, 21, 22, 23, 24, 25, 25, 25, 26, 27, 38, 40, 41,
          42, 43, 45, 53, 53, 54, 55, 56, 60, 61, 62, 62, 70, 72, 72, 73, 83, 84, 85, 91, 97, 98, 101, 103, 117, 119,
          128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150};
      const uint32_t code = below(40) ? kCodes[below(sizeof kCodes)] : below(256);
      uint32_t detail = below(3) ? below(5) : below(256);
      out.assign({uint8_t(code), 0, 0, 0});
      switch (code) {
        case 1: {  // CreateWindow
          detail = below(4) ? 24 : 32;
          put32(name()), put32(below(3) ? root : name()), put16(length() % 800), put16(length() % 500), lengths(2), put16(0), put16(below(3)), put32(0);
          const uint32_t set = below(3) ? 0x800 : below(2) ? 0xA00 : uint32_t(random());
          put32(set);
          for (int i = __builtin_popcount(set); i-- > 0;) put32(below(2) ? 0xFFFFFF : below(2));
          break;
        }
        case 2: put32(name()), put32(0x800), put32(below(2) ? 0x7FFFFF : uint32_t(random())); break;  // the events it wants
        case 7: put32(name()), put32(name()), lengths(2); break;  // ReparentWindow
        case 12: {  // ConfigureWindow
          const uint32_t set = below(128);
          put32(name()), put32(set);
          for (int i = __builtin_popcount(set); i-- > 0;) put32(below(6) ? length() : below(2) ? name() : uint32_t(random()));
          break;
        }
        case 18: {  // ChangeProperty
          const uint32_t n = below(9);
          put32(name()), put32(below(120)), put32(below(2) ? 4 : 6), put32(below(20) ? 8u << below(3) : below(256)), put32(below(20) ? n : uint32_t(random()));
          for (uint32_t i = 0; i < n; ++i) put32(below(120));
          break;
        }
        case 25:  // SendEvent
          put32(below(4) ? root : name()), put32(below(2) ? 0x180000 : uint32_t(random())), put32(33 | 32 << 8), put32(name());
          put32(below(120)), put32(below(3)), put32(below(120)), put32(below(120)), put32(0), put32(0);
          break;
        case 53: detail = below(3) ? 24 : below(2) ? 32 : 1, put32(name()), put32(root), put16(length() % 2000), put16(length() % 2000); break;  // CreatePixmap
        case 55: put32(name()), put32(root), put32(below(2) ? 4 : 0), put32(uint32_t(random())); break;  // CreateGC
        case 62: put32(name()), put32(name()), put32(name()), lengths(6); break;  // CopyArea
        case 70: put32(name()), put32(name()), lengths(4); break;  // PolyFillRectangle
        case 72: {  // PutImage
          const uint32_t width = below(200), height = below(50);
          detail = 2, put32(name()), put32(name()), put16(below(9) ? width : length()), put16(below(9) ? height : length()), lengths(2), put32(uint32_t(below(4) ? 24 : 32) << 8);
          out.resize(out.size() + width * height * 4, uint8_t(random()));
          break;
        }
        case 73: detail = 2, put32(name()), lengths(4), put32(~0u); break;  // GetImage
        default:
          if (code >= 128) detail = below(45);  // the extensions
          for (uint32_t i = below(12); i-- > 0;) put32(below(3) ? name() : below(2) ? length() : uint32_t(random()));
      }
      const uint32_t words = below(300) ? uint32_t(out.size() / 4) : below(20);
      out[1] = uint8_t(detail), out[2] = uint8_t(words), out[3] = uint8_t(words >> 8);
    }

    bool send() {
      char answers[65536];
      for (size_t done = 0; done < out.size();) {
        const ssize_t n = write(socket, &out[done], out.size() - done);
        while (read(socket, answers, sizeof answers) > 0) {}
        if (n > 0) {
          done += size_t(n);
          continue;
        }
        pollfd p{socket, POLLIN | POLLOUT, 0};
        poll(&p, 1, 100);
        if (p.revents & (POLLHUP | POLLERR) || Clock::now() > all.end) return false;
      }
      return true;
    }

    void run() {
      while (Clock::now() < all.end) {
        if (connect()) for (uint32_t i = below(4000); i-- > 0;) {
          request();
          if (!below(5)) all.shared[below(64)] = names + below(12);
          if (!send()) break;
          ++all.sent;
          if (below(30)) continue;
          monarch_x11::Input in{};  // and the player does something
          in.kind = monarch_x11::Input::Kind(below(7)), in.x = int(below(1700)) - 50, in.y = int(below(800)) - 40;
          in.code = int(below(below(2) ? 6 : 300)), in.down = below(2);
          monarch_x11::send(in);
        }
        close(socket);
      }
    }
  };
};

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);
  const unsigned seed = argc > 1 ? unsigned(atoi(argv[1])) : 1;
  static Film film;  // the server uses both until the process ends
  static Fuzzer fuzzer;
  monarch_x11::start(film, 1600, 720, sharedMemory);
  fuzzer.at.sun_path[0] = 0;  // no file: the name exists only while the test runs
  snprintf(fuzzer.at.sun_path + 1, sizeof fuzzer.at.sun_path - 1, "monarch-x11-fuzz-%d", int(getpid()));
  const int listening = socket(AF_UNIX, SOCK_STREAM, 0);
  if (bind(listening, reinterpret_cast<sockaddr*>(&fuzzer.at), sizeof fuzzer.at) || listen(listening, 8)) return perror("socket"), 2;
  monarch_x11::accept(listening, sharedMemory);
  fuzzer.end = Clock::now() + std::chrono::seconds(argc > 2 ? atoi(argv[2]) : 10);
  std::vector<std::thread> clients;
  for (unsigned i = 0; i < 4; ++i) clients.emplace_back([i, seed] { Fuzzer::Client{fuzzer, std::mt19937(seed * 100 + i), -1, 0, 0, {}}.run(); });
  for (auto& c : clients) c.join();
  printf("seed %u: %ld requests, %ld pictures\n", seed, fuzzer.sent.load(), film.pictures.load());
  fflush(stdout);
  _exit(fuzzer.sent < 1000 || !film.pictures);  // the server has no end
}
