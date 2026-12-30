#include "busy.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>

namespace monarch {

std::vector<uint64_t> busyFunctions(const std::string& path) {
  // A program that spends less of its time in this file would not get noticeably faster.
  constexpr double kShare = 0.01, kInstructionsPerMs = 5e6;
  // The rest is spread over many functions: each would cost more than it gives.
  constexpr double kCovered = 0.998;
  std::ifstream in(path);
  double time = 0, all = 0, covered = 0;
  in >> time;
  std::vector<std::pair<uint64_t, uint64_t>> counts;
  for (uint64_t a, n; in >> std::hex >> a >> std::dec >> n;) { counts.push_back({a, n}); all += double(n); }
  std::vector<uint64_t> busy;
  if (all < kShare * kInstructionsPerMs * time) return busy;
  for (auto& [a, n] : counts) {
    if (covered >= kCovered * all) break;
    covered += double(n);
    busy.push_back(a);
  }
  return busy;
}

bool hasBusyFunctions(const std::string& modules) {
  std::error_code none;
  for (auto& e : std::filesystem::directory_iterator(modules, none)) {
    const auto& p = e.path();
    if (p.extension() == ".again") return true;
    if (p.extension() == ".counts" && std::filesystem::exists(std::filesystem::path(p).replace_extension(".draft"), none) && !busyFunctions(p.string()).empty()) return true;
  }
  return false;
}

std::string listOf(const std::vector<uint64_t>& functions) {
  std::string s;
  for (uint64_t a : functions) { char line[20]; s.append(line, size_t(snprintf(line, sizeof line, "%llx\n", static_cast<unsigned long long>(a)))); }
  return s;
}

std::vector<uint64_t> readList(const std::string& path) {
  std::ifstream in(path);
  std::vector<uint64_t> all;
  for (uint64_t a; in >> std::hex >> a; in.ignore(1000, '\n')) all.push_back(a);
  return all;
}

}  // namespace monarch
