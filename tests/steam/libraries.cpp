// libraries <libraries.txt> <server folder> <root> <to> <have> <wanted, with commas> <program>...
// Loads from a folder instead of the network; a file <name>.cut there breaks the first connection.
#include "../../steam/libraries.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>

int main(int argc, char** argv) try {
  if (argc < 8) return 2;
  auto text = [](const std::string& path) { std::ifstream f(path, std::ios::binary); return std::string{std::istreambuf_iterator<char>(f), {}}; };
  const std::string server = argv[2], root = argv[3];
  std::set<std::string> wanted;
  std::istringstream names(argv[6]);
  for (std::string n; std::getline(names, n, ',');) wanted.insert(n);
  monarch_steam::Tools tools{
      [&](const std::string& url, uint64_t, const std::function<void(const void*, size_t)>& take) {
        const std::string name = url.substr(url.rfind('/') + 1), bytes = text(server + "/" + name);
        printf("asked for %s\n", url.c_str());
        if (bytes.empty()) throw std::runtime_error("no " + url);
        if (!remove((server + "/" + name + ".cut").c_str())) { take(bytes.data(), bytes.size() / 2); throw std::runtime_error("the connection broke"); }
        for (size_t at = 0; at < bytes.size(); at += 1000) take(bytes.data() + at, std::min<size_t>(1000, bytes.size() - at));
      },
      [&](const std::vector<std::string>& a) {  // tar -C <folder> -xf <file> --no-same-owner
        return system(("tar -C '" + root + a[2] + "' " + a[3] + " '" + root + a[4] + "' " + a[5]).c_str());
      },
      [](double done) { if (done < 0 || done > 1) abort(); }};
  auto report = monarch_steam::loadLibraries({argv + 7, argv + argc}, wanted, {text(argv[1]), {argv[5]}, argv[4], root}, tools);
  for (auto& n : report.loaded) printf("loaded %s\n", n.c_str());
  for (auto& n : report.unknown) printf("unknown %s\n", n.c_str());
  return 0;
} catch (std::exception& e) {
  printf("failed: %s\n", e.what());
  return 1;
}
