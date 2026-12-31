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
#include "../runtime/internal.h"
#include "progress.h"

namespace {

using Clock = std::chrono::steady_clock;

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

constexpr char kAgain[] = "Making the parts of the game faster that it uses most.";

// Much larger than all the rest of the app, so it is only there when something has to be translated.
void* translator(const char* function) {
  const char* update = getenv("MONARCH_UPDATE");  // see start/start.cpp
  const std::string newer = std::string(update ? update : "") + "/lib/libmonarchc.so";
  void* library = dlopen(access(newer.c_str(), R_OK) ? "libmonarchc.so" : newer.c_str(), RTLD_NOW | RTLD_LOCAL);
  return library ? dlsym(library, function) : nullptr;
}

std::string g_game;

}  // namespace

void monarch_app::translateWhatIsMissing(const std::string& game) {
  g_game = game;
  monarch_runtime::g_translate = [](const std::string& file, uint64_t address) {
    static auto* const run = reinterpret_cast<decltype(&monarch_translate_piece)>(translator("monarch_translate_piece"));
    char why[512] = "";
    if (run && run(file.c_str(), address, (g_game + "/modules").c_str(), (g_game + "/builtins.a").c_str(), why, sizeof why)) return true;
    fprintf(stderr, "monarch: it was not translated: %s\n", run ? why : dlerror());
    return false;
  };
}

void monarch_app::translate(const std::vector<std::string>& programs, const std::string& game, const std::string& version, const std::string& mark) {
  // Looking whether every file is still the same would take a second of each start.
  const std::string ready = game + "/modules/" + mark;
  const bool again = readFile(ready) == version;
  if (again && !monarch::hasBusyFunctions(game + "/modules")) return;
  beginProgress("Preparing the game");
  tellProgress(again ? kAgain : "Translating the game for this phone. This is done only once.", -1);
  auto* run = reinterpret_cast<decltype(&monarch_translate)>(translator("monarch_translate"));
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
