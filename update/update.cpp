#include "update.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <utility>

#include "../steam/sha256.h"
#include "signature.h"

namespace monarch_update {
namespace {

namespace fs = std::filesystem;

constexpr int kTries = 3;
constexpr uint64_t kLongestList = 1 << 20, kLargest = uint64_t(1) << 30;
constexpr char kList[] = "list", kOwn[] = "own";  // the signed list, and which of its files are here and not in the APK

[[noreturn]] void refuse(const std::string& why) { throw std::runtime_error("the update is not used: " + why); }

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

// The file is there as a whole or not at all, also after the battery ran out.
class Writer {
 public:
  explicit Writer(std::string path) : path_(std::move(path)), fd_(open((path_ + ".part").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) {
    if (fd_ < 0) fail();
  }
  ~Writer() { if (fd_ >= 0) close(fd_), unlink((path_ + ".part").c_str()); }
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;
  void add(const void* data, size_t size) {
    for (auto* p = static_cast<const char*>(data); size;) {
      const ssize_t n = write(fd_, p, size);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) fail();
      p += n, size -= size_t(n);
    }
  }
  void finish() {
    if (fsync(fd_) || rename((path_ + ".part").c_str(), path_.c_str())) fail();
    close(std::exchange(fd_, -1));
  }

 private:
  [[noreturn]] void fail() { throw std::runtime_error("cannot write " + path_ + ": " + strerror(errno)); }
  std::string path_;
  int fd_;
};

// The server has the files packed, by gzip.
class Unpacker {
 public:
  explicit Unpacker(std::string name) : name_(std::move(name)) { if (inflateInit2(&z_, 16 + MAX_WBITS) != Z_OK) refuse("no memory"); }
  ~Unpacker() { inflateEnd(&z_); }
  Unpacker(const Unpacker&) = delete;
  Unpacker& operator=(const Unpacker&) = delete;
  void add(const void* data, size_t size, const std::function<void(const void*, size_t)>& take) {
    z_.next_in = static_cast<Bytef*>(const_cast<void*>(data));
    z_.avail_in = uInt(size);
    do {
      if (ended_) refuse(name_ + " is damaged");  // something comes after the end
      z_.next_out = part_.data();
      z_.avail_out = uInt(part_.size());
      const int r = inflate(&z_, Z_NO_FLUSH);
      if (r == Z_BUF_ERROR) return;  // it wants more
      if (r != Z_OK && r != Z_STREAM_END) refuse(name_ + " is damaged");
      ended_ = r == Z_STREAM_END;
      if (const size_t n = part_.size() - z_.avail_out) take(part_.data(), n);
    } while (z_.avail_in || !z_.avail_out);
  }

 private:
  std::string name_;
  z_stream z_{};
  bool ended_ = false;
  std::vector<Bytef> part_ = std::vector<Bytef>(1 << 16);
};

void writeFile(const std::string& path, const std::string& text) {
  Writer w(path);
  w.add(text.data(), text.size());
  w.finish();
}

std::string sha256Of(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  monarch_steam::Sha256 sum;
  std::vector<char> part(1 << 16);
  while (in.read(part.data(), std::streamsize(part.size())) || in.gcount()) sum.add(part.data(), size_t(in.gcount()));
  return sum.finish();
}

template <class T> bool number(std::string_view s, T& n) {
  const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
  return error == std::errc() && end == s.data() + s.size();
}

std::string_view cut(std::string_view& rest, char at) {
  const size_t n = std::min(rest.find(at), rest.size());
  const std::string_view first = rest.substr(0, n);
  rest.remove_prefix(std::min(n + 1, rest.size()));
  return first;
}

bool isGoodPath(std::string_view path) {
  if (!path.starts_with("lib/") && !path.starts_with("game/")) return false;
  for (std::string_view rest = path; !rest.empty();) if (const auto part = cut(rest, '/'); part.empty() || part == "." || part == "..") return false;
  return path.back() != '/' && std::all_of(path.begin(), path.end(), [](unsigned char c) { return c > ' ' && c < 0x7f; });
}

struct State { int build = 0, base = 0, tries = 0, bad = 0; };  // base: the build in the APK, bad: the newest that did not work
std::string statePath(const App& app) { return app.folder + "/state"; }
State readState(const App& app) {
  State s;
  if (sscanf(readFile(statePath(app)).c_str(), "%d %d %d %d", &s.build, &s.base, &s.tries, &s.bad) != 4) return {};
  return s;
}
void writeState(const App& app, const State& s) {
  writeFile(statePath(app), std::to_string(s.build) + " " + std::to_string(s.base) + " " + std::to_string(s.tries) + " " + std::to_string(s.bad) + "\n");
}
std::string folderOf(const App& app, int build) { return app.folder + "/" + std::to_string(build); }

}  // namespace

List readList(std::string_view text, std::string_view key, std::string_view package) {
  constexpr std::string_view kSignature = "\nsignature ";
  const size_t end = text.rfind(kSignature);
  if (end == text.npos) refuse("it has no signature");
  std::string_view signature = text.substr(end + kSignature.size()), rest = text.substr(0, end + 1);
  if (signature.ends_with('\n')) signature.remove_suffix(1);
  if (!isSigned(rest, signature, key)) refuse("the signature is wrong");
  List list;
  auto line = [&](std::string_view name) {
    std::string_view all = cut(rest, '\n');
    if (cut(all, ' ') != name) refuse("its list has no " + std::string(name));
    return all;
  };
  int format = 0, loader = 0;
  if (!number(line("monarch"), format) || format != 1) refuse("its list has another form");
  if (line("package") != package) refuse("it is for another app");
  if (!number(line("loader"), loader) || loader > kLoader) refuse("it needs a new APK");
  if (!number(line("build"), list.build) || list.build <= 0) refuse("it has no number");
  uint64_t all = 0;
  while (!rest.empty()) {
    std::string_view l = cut(rest, '\n');
    File f;
    f.sha256 = cut(l, ' ');
    if (f.sha256.size() != 64 || f.sha256.find_first_not_of("0123456789abcdef") != std::string::npos || !number(cut(l, ' '), f.size) || !isGoodPath(l)) refuse("its list is damaged");
    if (f.size > kLargest || (all += f.size) > kLargest) refuse("it is too large");
    f.path = l;
    list.files.push_back(std::move(f));
  }
  return list;
}

bool look(const App& app, const Fetch& fetch, const Tell& tell) {
  std::string text;
  fetch("update.txt", [&](const void* data, size_t size) {
    if (text.size() + size > kLongestList) refuse("its list is too long");
    text.append(static_cast<const char*>(data), size);
  });
  const List list = readList(text, app.key, app.package);
  State state = readState(app);
  const bool have = state.base == app.build && state.build > app.build;
  if (list.build <= app.build || list.build <= state.bad || (have && list.build <= state.build)) return false;

  std::vector<const File*> missing;
  uint64_t all = 0, done = 0;
  std::string own;
  for (auto& f : list.files) if (app.sha256(f.path) != f.sha256) missing.push_back(&f), all += f.size, own += f.path + "\n";
  tell(0, all);
  const std::string made = app.folder + "/new";
  fs::remove_all(made);
  for (const File* f : missing) {
    const std::string path = made + "/" + f->path, before = have ? folderOf(app, state.build) + "/" + f->path : "";
    fs::create_directories(fs::path(path).parent_path());
    if (have && sha256Of(before) == f->sha256) {
      fs::copy_file(before, path);
      tell(done += f->size, all);
      continue;
    }
    Writer out(path);
    monarch_steam::Sha256 sum;
    uint64_t size = 0;
    Unpacker unpacker(f->path);
    fetch(f->sha256 + ".gz", [&](const void* packed, size_t length) {
      unpacker.add(packed, length, [&](const void* data, size_t n) {
        if ((size += n) > f->size) refuse(f->path + " is longer than it should be");
        sum.add(data, n);
        out.add(data, n);
        tell(done + size, all);
      });
    });
    if (size != f->size || sum.finish() != f->sha256) refuse(f->path + " is damaged");
    out.finish();
    done += size;
  }
  fs::create_directories(made);
  writeFile(made + "/" + kList, text);
  writeFile(made + "/" + kOwn, own);
  const std::string to = folderOf(app, list.build);
  fs::remove_all(to);
  fs::rename(made, to);
  writeState(app, {list.build, app.build, 0, state.bad});
  for (auto& e : fs::directory_iterator(app.folder)) if (e.is_directory() && e.path() != to) fs::remove_all(e.path());
  return true;
}

std::string choose(const App& app, bool counts) {
  State state = readState(app);
  if (!state.build) return {};
  const std::string folder = folderOf(app, state.build);
  if (state.base != app.build || state.build <= app.build) {  // made for an APK that is no longer there
    if (counts) fs::remove_all(folder), writeState(app, {0, 0, 0, state.bad});
    return {};
  }
  if (state.build <= state.bad) return {};
  std::string why;
  if (counts && state.tries >= kTries) why = "it did not start " + std::to_string(kTries) + " times";
  else try {
    const std::string own = "\n" + readFile(folder + "/" + kOwn);
    size_t good = 0;
    for (auto& f : readList(readFile(folder + "/" + kList), app.key, app.package).files) {
      if (own.find("\n" + f.path + "\n") == own.npos) continue;
      if (sha256Of(folder + "/" + f.path) != f.sha256) refuse(f.path + " is damaged");
      good++;
    }
    if (good != size_t(std::count(own.begin(), own.end(), '\n')) - 1) refuse("a file is not in its list");
  } catch (std::exception& e) {
    why = e.what();
  }
  if (!why.empty()) {
    fprintf(stderr, "monarch: build %d is not used any more: %s\n", state.build, why.c_str());
    if (counts) state.bad = state.build, writeState(app, state);
    return {};
  }
  if (counts) state.tries++, writeState(app, state);
  return folder;
}

void works(const App& app) {
  State state = readState(app);
  if (state.build && state.tries) state.tries = 0, writeState(app, state);
}

}  // namespace monarch_update
