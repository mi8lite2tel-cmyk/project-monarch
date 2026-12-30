// Unpacking of Steam's packages, with small ones that run.sh makes.
// Usage: archive unzip <file> <folder> | data <package.deb> | sha256 <file in odd pieces>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

#include "../../steam/archive.h"
#include "../../steam/sha256.h"

int main(int argc, char** argv) try {
  using namespace monarch_steam;
  if (argc == 4 && !strcmp(argv[1], "unzip")) return makeFolders(std::string(argv[3]) + "/"), unzip(argv[2], argv[3]), 0;
  if (argc != 3) return 2;
  const Mapped file(argv[2]);
  if (!strcmp(argv[1], "data")) {
    const std::string_view data = debianData(file.bytes());
    return fwrite(data.data(), 1, data.size(), stdout) != data.size();
  }
  Sha256 sum;
  size_t piece = 1;
  for (std::string_view rest = file.bytes(); !rest.empty(); piece = piece * 7 % 251 + 1) {
    const std::string_view now = rest.substr(0, piece);
    sum.add(now.data(), now.size());
    rest.remove_prefix(now.size());
  }
  puts(sum.finish().c_str());
} catch (std::exception& e) {
  puts(e.what());
  return 1;
}
