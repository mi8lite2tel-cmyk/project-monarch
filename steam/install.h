// Puts Valve's Steam client for ARM64 Linux into a folder of the app. Every file comes from
// Valve's own servers, except Mesa, which the client expects on the computer and which comes
// from Ubuntu. Nothing of it is part of Monarch.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace monarch_steam {

// The app gives its programs this folder as "/".
constexpr char kClient[] = "/home/steam/client";

struct Tools {
  // Loads `url` from the byte `from` on and gives the pieces to `take`. Throws if that ends early.
  // Called by several threads.
  std::function<void(const std::string& url, uint64_t from, const std::function<void(const void*, size_t)>& take)> load;
  // Runs a program of the folder and returns its exit code.
  std::function<int(const std::vector<std::string>& arguments)> run;
  std::function<void(double done)> progress;  // 0 to 1, called by several threads
};

// Loads what is new, checks it and unpacks it. What an earlier call finished stays, also if
// that call was stopped in the middle.
void install(const std::string& root, const Tools&);
bool installed(const std::string& root);

// What a program wants to know about the computer. For every start, because it changes.
struct Computer {
  uint32_t user;
  std::vector<std::string> nameServers;
};
// Locks that ended programs held in shared memory would stay for ever. Only while no program runs.
void forgetSharedMemory(const std::string& root);
void describeComputer(const std::string& root, const Computer&);

std::vector<std::string> startArguments();
std::vector<std::string> environment();

}  // namespace monarch_steam
