// A screen for tests: the picture is a file, the input comes from a pipe.
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

#include "server.h"

namespace monarch_x11 {
namespace {

class FileScreen final : public Screen {
 public:
  FileScreen(const std::string& path, int width, int height) {
    const size_t size = kHead + size_t(width) * size_t(height) * 4;
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 || ftruncate(fd, off_t(size))) throw std::runtime_error("cannot write " + path);
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) throw std::runtime_error("cannot map " + path);
    head_ = static_cast<uint32_t*>(p);
  }
  void show(const uint32_t* pixels, int width, int height, int stride) override {
    __atomic_fetch_add(&head_[2], 1, __ATOMIC_SEQ_CST);  // odd: the picture is being written
    head_[0] = uint32_t(width);
    head_[1] = uint32_t(height);
    for (int y = 0; y < height; y++) memcpy(head_ + kHead / 4 + y * width, pixels + y * stride, size_t(width) * 4);
    __atomic_fetch_add(&head_[2], 1, __ATOMIC_SEQ_CST);
  }

 private:
  static constexpr size_t kHead = 16;  // width, height, count, 0
  uint32_t* head_;
};

void readInput(std::string path) {
  FILE* f = fopen(path.c_str(), "r+e");  // also open for writing: does not end when a writer leaves
  if (!f) return;
  char word[16];
  int a, b;
  while (fscanf(f, "%15s %d %d", word, &a, &b) == 3) {
    std::string kind = word;
    if (kind == "motion") send({Input::Motion, a, b});
    if (kind == "move") send({Input::Move, a, b});
    if (kind == "button") send({Input::Button, 0, 0, a, b != 0});
    if (kind == "key") send({Input::Key, 0, 0, a, b != 0});
    if (kind == "close") send({Input::Close});
  }
}

}  // namespace

void startInDirectory(const char* setting) {
  int width, height, at = 0;
  if (sscanf(setting, "%dx%d:%n", &width, &height, &at) != 2 || !at || width < 1 || height < 1 || width > 32767 || height > 32767)
    throw std::runtime_error("MONARCH_SCREEN has to look like 1280x720:<directory>");
  std::string directory = setting + at;
  start(*new FileScreen(directory + "/screen", width, height), width, height);
  if (mkfifo((directory + "/input").c_str(), 0600) && errno != EEXIST) throw std::runtime_error("cannot create " + directory + "/input");
  std::thread(readInput, directory + "/input").detach();
}

}  // namespace monarch_x11
