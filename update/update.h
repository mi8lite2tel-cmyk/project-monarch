// Newer versions of Monarch without another APK. An update is a signed list of files with their
// SHA-256; only those are loaded that the app does not have. The loader (android/start) looks for one
// before anything else of Monarch runs, and starts the newest version that works.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace monarch_update {

constexpr int kLoader = 1;  // grows when an update needs something that an older loader does not do

struct File { std::string sha256; uint64_t size; std::string path; };
struct List { int build = 0; std::vector<File> files; };

// Throws if the list is not signed with the key, not whole, or for another app.
// Paths are lib/<library> and game/<file>, as in the APK.
List readList(std::string_view text, std::string_view key, std::string_view package);

// The app as it is installed.
struct App {
  std::string folder;   // where updates may lie
  std::string package, key;
  int build;
  std::function<std::string(const std::string& path)> sha256;  // of a file in the APK, empty if there is none
};

// Gives a file of the server in pieces. Throws if that does not work.
using Fetch = std::function<void(const std::string& name, const std::function<void(const void*, size_t)>& take)>;
using Tell = std::function<void(uint64_t done, uint64_t all)>;

// Loads a newer version if there is one. True: choose() will give it. The server has "update.txt" and the
// files as "<SHA-256>.gz". The first call of `tell` comes before anything of the version in use is touched.
bool look(const App&, const Fetch&, const Tell&);

// The folder of the version to start; empty for the one in the APK. `counts`: this is a new start of the app.
// An update that was started three times without works() after it is not used again.
std::string choose(const App&, bool counts);
void works(const App&);

}  // namespace monarch_update
