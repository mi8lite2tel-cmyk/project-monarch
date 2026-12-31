#include "translate.h"

#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>

#include "../compiler/busy.h"
#include "../compiler/shared.h"
#include "progress.h"

namespace {

using Clock = std::chrono::steady_clock;

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

constexpr char kAgain[] = "Making the parts of the game faster that it uses most.";

}  // namespace

void monarch_app::translate(const std::vector<std::string>& programs, const std::string& game, const std::string& version, const std::string& mark) {
  // Looking whether every file is still the same would take a second of each start.
  const std::string ready = game + "/modules/" + mark;
  const bool again = readFile(ready) == version;
  if (again && !monarch::hasBusyFunctions(game + "/modules")) return;
  beginProgress("Preparing the game");
  tellProgress(again ? kAgain : "Translating the game for this phone. This is done only once.", -1);
  const char* update = getenv("MONARCH_UPDATE");  // see start/start.cpp
  const std::string newer = std::string(update ? update : "") + "/lib/libmonarchc.so";
  void* library = dlopen(access(newer.c_str(), R_OK) ? "libmonarchc.so" : newer.c_str(), RTLD_NOW | RTLD_LOCAL);
  auto* run = library ? reinterpret_cast<decltype(&monarch_translate)>(dlsym(library, "monarch_translate")) : nullptr;
  if (!run) throw std::runtime_error(dlerror());
  const std::string root = game + "/root", modules = game + "/modules", libraries = game + "/ready", builtins = game + "/builtins.a";
  std::vector<const char*> names;
  for (auto& p : programs) names.push_back(p.c_str());
  monarch_translation t{names.data(), names.size(), root.c_str(), modules.c_str(), libraries.c_str(), builtins.c_str(),
                        [](void* again, const char* file, double done) {
                          static std::string last;  // the log shows how far it came
                          if (last != file) fprintf(stderr, "monarch: translating %s, %d %%\n", (last = file).c_str(), int(done * 100));
                          tellProgress(again ? kAgain : "Translating " + std::string(file) + " for this phone. This is done only once.", done);
                        }, again ? &t : nullptr, {}};
  const auto began = Clock::now();
  const bool good = run(&t);
  rusage used{};
  getrusage(RUSAGE_SELF, &used);
  const std::string memory = std::to_string(used.ru_maxrss >> 10) + " MB of memory";
  fprintf(stderr, "monarch: %s, %u cores, %s\n", t.result, unsigned(sysconf(_SC_NPROCESSORS_CONF)), memory.c_str());
  if (!good && !again) throw std::runtime_error("the game could not be translated");  // otherwise it still runs as before
  const std::string time = minutes(std::chrono::duration<double>(Clock::now() - began).count());
  if (again) endProgress();
  else endProgress("The game is ready", "Translated in " + time + " with " + memory + ".\nPlay for a while, then start the game again: it will be faster.", "Play");
  std::ofstream(ready, std::ios::binary) << version;
}
