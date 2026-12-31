#include "libraries.h"

#include <elf.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "archive.h"
#include "sha256.h"

namespace monarch_steam {
namespace {

namespace fs = std::filesystem;

constexpr char kPool[] = "https://archive.ubuntu.com/ubuntu/pool/";

struct Package {
  std::string url, sha256;
  uint64_t size = 0;
  std::vector<std::string> libraries;
};

struct List {
  std::vector<Package> packages;
  std::map<std::string, size_t, std::less<>> byLibrary;

  explicit List(const std::string& text) {
    std::istringstream in(text);
    std::string line;
    std::getline(in, line);  // says what the file is
    while (std::getline(in, line) && !line.empty()) {
      std::istringstream words(line);
      Package p;
      words >> p.url >> p.size >> p.sha256;
      if (!words || p.sha256.size() != 64) throw std::runtime_error("the app's list of libraries is damaged");
      packages.push_back(std::move(p));
    }
    std::string name;
    for (size_t n; in >> name >> n;) {
      if (n >= packages.size()) throw std::runtime_error("the app's list of libraries is damaged");
      byLibrary[name] = n;
      packages[n].libraries.push_back(name);
    }
  }
};

template <class T> bool read(std::string_view bytes, uint64_t at, T& out) {
  if (at > bytes.size() || bytes.size() - at < sizeof out) return false;
  memcpy(&out, bytes.data() + at, sizeof out);
  return true;
}

// The names after NEEDED. Files that are not for x86-64 Linux need nothing.
std::vector<std::string> neededBy(const std::string& path) {
  const Mapped file(path);
  const std::string_view bytes = file.bytes();
  Elf64_Ehdr h;
  if (!read(bytes, 0, h) || memcmp(h.e_ident, ELFMAG, SELFMAG) || h.e_ident[EI_CLASS] != ELFCLASS64 || h.e_machine != EM_X86_64) return {};
  std::vector<Elf64_Phdr> parts(h.e_phnum);
  for (size_t i = 0; i < parts.size(); i++) if (!read(bytes, h.e_phoff + i * sizeof(Elf64_Phdr), parts[i])) return {};
  std::vector<uint64_t> names;
  uint64_t table = 0, size = 0;
  for (auto& p : parts) {
    if (p.p_type != PT_DYNAMIC) continue;
    Elf64_Dyn d;
    for (uint64_t at = p.p_offset; read(bytes, at, d) && d.d_tag != DT_NULL; at += sizeof d) {
      if (d.d_tag == DT_NEEDED) names.push_back(d.d_un.d_val);
      if (d.d_tag == DT_STRTAB) table = d.d_un.d_ptr;
      if (d.d_tag == DT_STRSZ) size = d.d_un.d_val;
    }
  }
  std::vector<std::string> out;
  for (auto& p : parts) {
    if (p.p_type != PT_LOAD || table < p.p_vaddr || table - p.p_vaddr >= p.p_filesz) continue;
    const uint64_t at = p.p_offset + (table - p.p_vaddr);
    if (at > bytes.size() || size > bytes.size() - at) return {};
    const std::string_view strings = bytes.substr(at, size);
    for (uint64_t n : names) if (n < strings.size()) out.emplace_back(strings.substr(n, strings.find('\0', n) - n));
    break;
  }
  return out;
}

class Loader {
 public:
  Loader(const LibraryPlaces& places, const Tools& tools) : places_(places), tools_(tools), list_(places.list) {}

  bool offers(const std::string& name) const { return list_.byLibrary.count(name) != 0; }

  void load(const std::string& name) {
    const Package& p = list_.packages[list_.byLibrary.find(name)->second];
    fprintf(stderr, "monarch: the game needs %s, loading %s\n", name.c_str(), p.url.substr(p.url.rfind('/') + 1).c_str());
    const std::string bytes = fetch(p);
    // The package is for a system of its own: only its libraries go into that of the games.
    const std::string folder = "/tmp/monarch-library", data = folder + "/data.tar", inside = places_.root + folder;
    fs::remove_all(inside);
    makeFolders(inside + "/files/");
    writeFile(places_.root + data, debianData(bytes));
    if (const int code = tools_.run({"/usr/bin/tar", "-C", folder + "/files", "-xf", data, "--no-same-owner"})) throw std::runtime_error("cannot unpack " + p.url + ", code " + std::to_string(code));
    makeFolders(places_.to + "/");
    for (auto& library : p.libraries) {
      const std::string from = find(inside + "/files", library), to = places_.to + "/" + library;
      if (from.empty()) { if (library == name) throw std::runtime_error(p.url + " has no " + name); continue; }
      fs::copy_file(from, to + ".new", fs::copy_options::overwrite_existing);
      fs::rename(to + ".new", to);
    }
    fs::remove_all(inside);
  }

 private:
  std::string fetch(const Package& p) {
    for (int attempt = 1;; attempt++) try {
      std::string bytes;
      Sha256 sum;
      tools_.load(kPool + p.url, 0, [&](const void* data, size_t n) {
        if (n > p.size - bytes.size()) throw std::runtime_error(p.url + " is too long");
        bytes.append(static_cast<const char*>(data), n);
        sum.add(data, n);
        tools_.progress(double(bytes.size()) / double(p.size));
      });
      if (bytes.size() < p.size) throw std::runtime_error(p.url + " came only in part");
      if (sum.finish() != p.sha256) throw std::runtime_error(p.url + " is damaged");
      return bytes;
    } catch (std::exception& e) {
      fprintf(stderr, "monarch: attempt %d: %s\n", attempt, e.what());
      if (attempt == 3) throw;
      std::this_thread::sleep_for(std::chrono::seconds(attempt));
    }
  }

  // Follows the links by hand: as they stand they lead into the system of the phone.
  static std::string find(const std::string& root, const std::string& library) {
    for (const char* place : {"/usr/lib/x86_64-linux-gnu/", "/lib/x86_64-linux-gnu/"}) {
      fs::path at = place + library;
      for (int links = 0; links < 8; links++) {
        const std::string path = root + at.lexically_normal().string();
        struct stat s;
        if (lstat(path.c_str(), &s)) break;
        if (S_ISREG(s.st_mode)) return path;
        if (!S_ISLNK(s.st_mode)) break;
        const fs::path target = fs::read_symlink(path);
        at = target.is_absolute() ? target : at.parent_path() / target;
      }
    }
    return {};
  }

  const LibraryPlaces& places_;
  const Tools& tools_;
  const List list_;
};

}  // namespace

LibraryReport loadLibraries(const std::vector<std::string>& programs, const std::set<std::string>& wanted, const LibraryPlaces& places, const Tools& tools) {
  LibraryReport report;
  std::map<std::string, std::string> own;  // of the game, by name
  for (auto& p : programs) own.try_emplace(fs::path(p).filename(), p);
  auto known = [&](const std::string& name) -> std::string {
    if (auto at = own.find(name); at != own.end()) return at->second;
    for (auto& folder : places.have) if (std::string path = folder + "/" + name; !access(path.c_str(), R_OK)) return path;
    if (std::string path = places.to + "/" + name; !access(path.c_str(), R_OK)) return path;
    return {};
  };
  std::unique_ptr<Loader> loader;  // reads the list only if there is a reason
  std::set<std::string> seen, asked;
  std::deque<std::string> files;
  auto need = [&](const std::string& name) {
    if (name.find('/') != name.npos || !asked.insert(name).second) return;
    std::string path = known(name);
    if (path.empty()) {
      if (!loader) loader = std::make_unique<Loader>(places, tools);
      if (!loader->offers(name)) { report.unknown.push_back(name); return; }
      loader->load(name);
      report.loaded.push_back(name);
      path = places.to + "/" + name;
    }
    files.push_back(path);
  };
  auto follow = [&] {
    while (!files.empty()) {
      const std::string file = files.front();
      files.pop_front();
      if (seen.insert(file).second) for (auto& name : neededBy(file)) need(name);
    }
  };
  if (programs.empty()) return report;
  files.push_back(programs[0]);
  follow();
  if (!wanted.empty())
    for (size_t i = 1; i < programs.size(); i++)
      for (auto& name : neededBy(programs[i])) if (wanted.count(name) && known(name).empty()) { need(name); follow(); }
  return report;
}

}  // namespace monarch_steam
