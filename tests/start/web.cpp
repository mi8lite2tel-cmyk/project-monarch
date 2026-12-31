// Stands in for android/web.cpp: the server is a folder. A file "slow" there holds back every answer for so many seconds.
#include "../../android/web.h"

#include <unistd.h>

#include <fstream>
#include <stdexcept>

namespace monarch_app {
void load(JavaVM*, const std::string& url, uint64_t, const std::function<void(const void*, size_t)>& take) {
  int seconds = 0;
  std::ifstream(url.substr(0, url.rfind('/')) + "/slow") >> seconds;
  sleep(unsigned(seconds));
  fprintf(stderr, "loads %s\n", url.substr(url.rfind('/') + 1).c_str());
  std::ifstream in(url, std::ios::binary);
  if (!in) throw std::runtime_error("no " + url.substr(url.rfind('/') + 1));
  char part[1000];
  while (in.read(part, sizeof part) || in.gcount()) take(part, size_t(in.gcount()));
}
}  // namespace monarch_app
