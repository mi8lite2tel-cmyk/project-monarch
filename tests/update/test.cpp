// Updates of the app (update/): only what is signed and whole is used, and one that does not work is given up.
// Usage: test <folder with key.txt, other.txt and the lists that run.sh signed>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>

#include "../../steam/sha256.h"
#include "../../update/signature.h"
#include "../../update/update.h"

namespace fs = std::filesystem;
using namespace monarch_update;

static int g_failed = 0;
#define CHECK(x) do { if (!(x)) printf("line %d: not true: %s\n", __LINE__, #x), g_failed++; } while (0)

static std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("no file " + path);
  return {std::istreambuf_iterator<char>(in), {}};
}
static void writeFile(const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }
static std::string sumOf(const std::string& s) { monarch_steam::Sha256 sum; sum.add(s.data(), s.size()); return sum.finish(); }
static std::string messageOf(auto f) { try { f(); return ""; } catch (std::exception& e) { return e.what(); } }

int main(int, char** argv) {
  fs::current_path(argv[1]);
  const std::string key = readFile("key.txt").substr(0, 512), other = readFile("other.txt").substr(0, 512), good = readFile("server/74.txt");

  // ---- the signature
  const size_t at = good.rfind("\nsignature ");
  const std::string text = good.substr(0, at + 1), signature = good.substr(at + 11, 512);
  CHECK(isSigned(text, signature, key));
  CHECK(!isSigned(text, signature, other));
  CHECK(!isSigned(text + " ", signature, key));
  CHECK(!isSigned("", signature, key));
  for (size_t i : {0, 1, 255, 510, 511}) { std::string s = signature; s[i] = s[i] == '0' ? '1' : '0'; CHECK(!isSigned(text, s, key)); }
  for (std::string s : {std::string(512, '0'), std::string(511, '0') + "1", key, std::string(512, 'f'), signature.substr(1), std::string(), std::string(512, 'g')}) CHECK(!isSigned(text, s, key));
  CHECK(!isSigned(text, signature, std::string(512, '0')));

  // ---- the list
  const std::string package = "org.example.app";
  const List list = readList(good, key, package);
  CHECK(list.build == 74 && list.files.size() == 3 && list.files[0].path == "game/files");
  auto why = [&](const std::string& name) { return messageOf([&] { readList(readFile("server/" + name), key, package); }); };
  CHECK(messageOf([&] { readList(good, key, "org.example.other"); }).ends_with("it is for another app"));
  CHECK(messageOf([&] { readList(text, key, package); }).ends_with("it has no signature"));
  CHECK(messageOf([&] { readList(good.substr(0, good.size() - 9), key, package); }).ends_with("the signature is wrong"));
  CHECK(why("loader.txt").ends_with("it needs a new APK"));
  CHECK(why("outside.txt").ends_with("its list is damaged"));
  CHECK(why("absolute.txt").ends_with("its list is damaged"));
  CHECK(why("large.txt").ends_with("it is too large"));

  // ---- loading
  std::map<std::string, std::string> apk{{"game/files", "73"}, {"game/same", "the same in all of them"}, {"lib/libmonarch.so", "build 73"}};
  App app{"updates", package, key, 73, [&](const std::string& path) { return apk.count(path) ? sumOf(apk[path]) : ""; }};
  fs::remove_all("updates");
  fs::create_directories("updates");
  std::string offered = "74.txt", broken;
  int loaded = 0;
  bool cut = false;
  const Fetch fetch = [&](const std::string& name, auto& take) {
    std::string s = readFile("server/" + (name == "update.txt" ? offered : name));
    if (name != "update.txt") loaded++;
    if (name == broken) s[s.size() / 2] ^= 1;
    for (size_t i = 0; i < s.size(); i += 5) {
      if (cut && name != "update.txt" && i) throw std::runtime_error("the connection broke off");
      take(s.data() + i, std::min<size_t>(5, s.size() - i));
    }
  };
  uint64_t done = 0, all = 0;
  const Tell tell = [&](uint64_t d, uint64_t a) { CHECK(d >= done && d <= a); done = d, all = a; };
  CHECK(choose(app, true).empty());

  cut = true;  // nothing of a broken one is ever used
  CHECK(messageOf([&] { look(app, fetch, tell); }) == "the connection broke off");
  CHECK(choose(app, true).empty());
  cut = false, done = 0;
  broken = list.files[2].sha256 + ".gz";
  CHECK(messageOf([&] { look(app, fetch, tell); }).ends_with("lib/libmonarch.so is damaged"));
  CHECK(choose(app, true).empty());

  broken = "", done = 0, loaded = 0;
  CHECK(look(app, fetch, tell));
  CHECK(loaded == 2 && done == all && all > 0);  // not the one that is the same
  CHECK(choose(app, false) == "updates/74" && readFile("updates/74/lib/libmonarch.so") == "build 74" && !fs::exists("updates/74/game/same"));
  loaded = 0;
  CHECK(!look(app, fetch, tell) && !loaded);  // it is here already

  // ---- one that does not work
  for (int i = 0; i < 2; i++) CHECK(choose(app, true) == "updates/74");
  works(app);
  for (int i = 0; i < 3; i++) CHECK(choose(app, true) == "updates/74");
  CHECK(choose(app, false) == "updates/74");  // the game's process does not count
  CHECK(choose(app, true).empty());
  CHECK(choose(app, true).empty() && choose(app, false).empty());
  CHECK(!look(app, fetch, tell));  // and is not loaded again
  offered = "75.txt", loaded = 0, done = 0;
  CHECK(look(app, fetch, tell) && loaded == 1);  // the rest is from the one before
  CHECK(choose(app, true) == "updates/75" && !fs::exists("updates/74"));
  offered = "74.txt";
  CHECK(!look(app, fetch, tell) && choose(app, false) == "updates/75");  // never back

  // ---- damage on the phone, and a new APK
  writeFile("updates/75/lib/libmonarch.so", "build 7x");
  CHECK(choose(app, false).empty());
  writeFile("updates/75/lib/libmonarch.so", "build 75");
  CHECK(choose(app, false) == "updates/75");
  app.build = 76;
  CHECK(choose(app, true).empty() && !fs::exists("updates/75"));
  offered = "75.txt";
  CHECK(!look(app, fetch, tell));
  if (g_failed) return 1;
  puts("update: only signed and whole updates are used, and one that fails is given up");
}
