#include "install.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "archive.h"
#include "sha256.h"

namespace monarch_steam {
namespace {

namespace fs = std::filesystem;

constexpr char kSteam[] = "https://client-update.steamstatic.com/", kList[] = "steam_client_publicbeta_linuxarm64";
constexpr char kUbuntu[] = "https://ports.ubuntu.com/ubuntu-ports/pool/";

struct Package {
  std::string name, url, sha256;
  uint64_t size;
};

// Mesa of Ubuntu 20.04: the client's own system is of the same age and has the same glibc.
const Package kMesa[] = {
#include "mesa.inc"
};

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

void link(const std::string& target, const std::string& path) {
  makeFolders(path);
  unlink(path.c_str());
  if (symlink(target.c_str(), path.c_str())) throw std::runtime_error("cannot make the link " + path + ": " + strerror(errno));
}

// The list has the form  "linuxarm64" { "version" "17..." "<package>" { "file" "..." "size" "..." "sha2" "..." } ... }
std::vector<Package> parse(const std::string& list) {
  std::vector<Package> all;
  std::vector<std::string> words;
  int depth = 0;
  for (size_t at = 0; (at = list.find_first_of("\"{}", at)) != list.npos; at++) {
    if (list[at] == '"') {
      const size_t end = list.find('"', at + 1);
      if (end == list.npos) break;
      words.push_back(list.substr(at + 1, end - at - 1));
      at = end;
    } else if (list[at] == '{') {
      if (++depth == 2 && !words.empty()) all.push_back({words.back(), {}, {}, 0});
      words.clear();
    } else {
      if (depth-- == 2 && !all.empty())
        for (size_t i = 0; i + 1 < words.size(); i += 2) {
          if (words[i] == "file") all.back().url = kSteam + words[i + 1];
          if (words[i] == "size") all.back().size = strtoull(words[i + 1].c_str(), nullptr, 10);
          if (words[i] == "sha2") all.back().sha256 = words[i + 1];
        }
      words.clear();
    }
  }
  std::erase_if(all, [](const Package& p) { return p.sha256.size() != 64 || p.name.find('/') != p.name.npos; });
  if (depth || all.empty()) throw std::runtime_error("Steam's list of files is damaged");
  return all;
}

class Installer {
 public:
  Installer(const std::string& root, const Tools& tools) : root_(root), client_(root + kClient), work_(root + "/../steam-parts"), tools_(tools) {}

  void run() {
    makeFolders(work_ + "/");
    std::string list;
    try {
      tools_.load(std::string(kSteam) + kList, 0, [&](const void* p, size_t n) { list.append(static_cast<const char*>(p), n); });
    } catch (std::exception&) {
      if (installed(root_)) return;  // without a network the client starts as it is
      throw;
    }
    std::vector<std::pair<Package, bool>> parts;  // true: a Debian package
    for (auto& p : parse(list)) parts.push_back({p, false});
    for (auto& p : kMesa) parts.push_back({p, true});
    std::erase_if(parts, [&](auto& p) { return readFile(stamp(p.first)) == p.first.sha256; });
    if (parts.empty()) return;
    unlink(ready(root_).c_str());
    for (auto& p : parts) all_ += p.first.size;
    // The largest first: then no thread is left alone with one at the end.
    std::sort(parts.begin(), parts.end(), [](auto& a, auto& b) { return a.first.size > b.first.size; });
    bool runtime = false;
    for (auto& p : parts) runtime |= p.first.name.starts_with("runtime_");
    std::vector<std::string> debian;
    std::atomic<size_t> next = 0;
    std::mutex busy;
    std::exception_ptr failure;
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; i++) threads.emplace_back([&] {
      for (size_t n; (n = next++) < parts.size();) try {
        const Package& p = parts[n].first;
        const std::string file = fetch(p);
        if (parts[n].second) continue;  // needs programs of the runtime
        unzip(file, client_);
        finish(p, file);
      } catch (...) {
        std::lock_guard lock(busy);
        if (!failure) failure = std::current_exception();
        next = parts.size();
      }
    });
    for (auto& t : threads) t.join();
    if (failure) std::rethrow_exception(failure);
    if (runtime) makeSystem();
    for (auto& [p, isDebian] : parts) if (isDebian) unpackDebian(p);
    makeHome();
    writeFile(ready(root_), "");
    tools_.progress(1);
  }
  static std::string ready(const std::string& root) { return root + "/../steam-parts/ready"; }

 private:
  std::string stamp(const Package& p) const { return work_ + "/" + p.name + ".done"; }
  void finish(const Package& p, const std::string& file) {
    writeFile(stamp(p), p.sha256);
    unlink(file.c_str());
  }

  // Goes on where an earlier attempt stopped.
  std::string fetch(const Package& p) {
    const std::string file = work_ + "/" + p.sha256;
    for (int attempt = 1;; attempt++) try {
      Sha256 sum;
      uint64_t have = 0;
      const int fd = open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (fd < 0) throw std::runtime_error("cannot write " + file + ": " + strerror(errno));
      struct Close { int fd; ~Close() { close(fd); } } closes{fd};
      std::vector<char> old(1 << 18);
      for (ssize_t n; (n = read(fd, old.data(), old.size())) > 0; have += uint64_t(n)) sum.add(old.data(), size_t(n));
      if (have > p.size) { unlink(file.c_str()); throw std::runtime_error(p.name + " is too long"); }
      advance(p, have);
      if (have < p.size) tools_.load(p.url, have, [&](const void* data, size_t n) {
        if (n > p.size - have) throw std::runtime_error(p.name + " is too long");
        sum.add(data, n);
        for (size_t at = 0; at < n;) {
          const ssize_t w = write(fd, static_cast<const char*>(data) + at, n - at);
          if (w < 0) throw std::runtime_error("cannot write " + file + ": " + strerror(errno));
          at += size_t(w);
        }
        have += n;
        advance(p, have);
      });
      if (have < p.size) throw std::runtime_error(p.name + " came only in part");
      if (sum.finish() != p.sha256) { unlink(file.c_str()); throw std::runtime_error(p.name + " is damaged"); }
      return file;
    } catch (std::exception& e) {
      fprintf(stderr, "steam: attempt %d: %s\n", attempt, e.what());
      if (attempt == 5) throw;
      std::this_thread::sleep_for(std::chrono::seconds(attempt));
    }
  }
  // Unpacking goes along with loading and counts for nothing.
  void advance(const Package& p, uint64_t have) {
    std::lock_guard lock(counting_);
    uint64_t& before = loaded_[p.name];
    if (have > before) sum_ += have - before, before = have;
    tools_.progress(0.98 * double(sum_) / double(all_));
  }

  // The runtime contains a whole system, but its links stand in a list of their own because
  // Steam's packages could not always hold them.
  void makeSystem() {
    const std::string parts = std::string(kClient) + "/steamrtarm64/pv-runtime/steam-runtime-steamrt";
    std::string newest;
    for (auto& e : fs::directory_iterator(root_ + parts)) {
      const std::string name = e.path().filename();
      if (name.starts_with("steamrt3c_platform_") && fs::exists(e.path() / "usr-mtree.txt.gz") && (newest.empty() || e.last_write_time() > fs::last_write_time(root_ + parts + "/" + newest))) newest = name;
    }
    if (newest.empty()) throw std::runtime_error("Steam's runtime has another form than expected");
    const std::string system = parts + "/" + newest, files = root_ + system + "/files";
    std::istringstream list(gunzip(Mapped(root_ + system + "/usr-mtree.txt.gz").bytes()));
    for (std::string line; std::getline(list, line);) {
      if (!line.starts_with("./")) continue;
      std::istringstream words(line);
      std::string word, type, target, content;
      words >> word;
      const std::string path = files + "/" + plain(word.substr(2));
      while (words >> word) {
        if (word.starts_with("type=")) type = word.substr(5);
        if (word.starts_with("link=")) target = plain(word.substr(5));
        if (word.starts_with("content=")) content = plain(word.substr(8));
      }
      std::error_code none;
      if ((path + "/").find("/../") != path.npos) throw std::runtime_error("Steam's runtime names a file outside: " + path);
      if (type == "dir") fs::create_directories(path, none);
      else if (type == "link" && fs::symlink_status(path, none).type() == fs::file_type::not_found) link(target[0] == '/' ? root_ + target : target, path);
      else if (!content.empty() && !fs::exists(path, none) && fs::exists(files + "/" + content, none)) fs::copy_file(files + "/" + content, path);
    }
    if (std::error_code none; fs::is_directory(fs::symlink_status(root_ + "/usr", none))) throw std::runtime_error("/usr is not Steam's");
    link(system.substr(1) + "/files", root_ + "/usr");
    for (const char* name : {"bin", "sbin", "lib"}) link(std::string("usr/") + name, root_ + "/" + name);
    for (const char* name : {"etc", "tmp", "dev/shm", "proc", "sys", "run", "var/tmp", "opt"}) makeFolders(root_ + "/" + name + "/");
    fs::copy(files + "/etc", root_ + "/etc", fs::copy_options::recursive | fs::copy_options::overwrite_existing | fs::copy_options::copy_symlinks);
    std::string certificates;
    for (auto& e : fs::directory_iterator(files + "/share/ca-certificates/mozilla")) certificates += readFile(e.path()) + "\n";
    writeFile(root_ + "/etc/ssl/certs/ca-certificates.crt", certificates);
  }
  // Names in the list have \040 for a space.
  static std::string plain(const std::string& s) {
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
      if (s[i] == '\\' && i + 3 < s.size()) r += char(strtol(s.substr(i + 1, 3).c_str(), nullptr, 8)), i += 3;
      else r += s[i];
    }
    return r;
  }

  void unpackDebian(const Package& p) {
    const std::string file = work_ + "/" + p.sha256, data = "/tmp/" + p.name + ".tar.xz";
    makeFolders(root_ + "/opt/mesa/");
    writeFile(root_ + data, debianData(Mapped(file).bytes()));
    if (const int code = tools_.run({"/usr/bin/tar", "-C", "/opt/mesa", "-xJf", data, "--no-same-owner"})) throw std::runtime_error("cannot unpack " + p.name + ", code " + std::to_string(code));
    unlink((root_ + data).c_str());
    finish(p, file);
  }

  void makeHome() {
    const std::string steam = root_ + "/home/steam/.steam/";
    for (auto [name, folder] : {std::pair{"root", ""}, {"steam", ""}, {"sdk64", "/linux64"}, {"sdkarm64", "/linuxarm64"}}) link(client_ + folder, steam + name);
    makeFolders(client_ + "/logs/");
    if (readFile(root_ + "/etc/machine-id").empty()) {
      uint8_t bytes[16];
      std::string id;
      if (getrandom(bytes, sizeof bytes, 0) != sizeof bytes) throw std::runtime_error("no random numbers");
      for (uint8_t b : bytes) for (int shift : {4, 0}) id += "0123456789abcdef"[b >> shift & 15];
      writeFile(root_ + "/etc/machine-id", id + "\n");
    }
  }

  const std::string root_, client_, work_;
  const Tools& tools_;
  std::mutex counting_;
  std::map<std::string, uint64_t> loaded_;
  uint64_t all_ = 0, sum_ = 0;
};

void empty(const std::string& folder) {
  std::error_code none;
  for (auto& e : fs::directory_iterator(folder, none)) fs::remove_all(e.path(), none);
}

}  // namespace

void install(const std::string& root, const Tools& tools) { Installer(root, tools).run(); }
bool installed(const std::string& root) { return !access(Installer::ready(root).c_str(), F_OK); }

void forgetSharedMemory(const std::string& root) { empty(root + "/dev/shm"); }

void describeComputer(const std::string& root, const Computer& c) {
  const std::string user = std::to_string(c.user);
  writeFile(root + "/etc/passwd", "root:x:0:0:root:/root:/bin/sh\nsteam:x:" + user + ":" + user + ":steam:/home/steam:/bin/bash\n");
  writeFile(root + "/etc/group", "root:x:0:\nsteam:x:" + user + ":\n");
  writeFile(root + "/etc/hosts", "127.0.0.1 localhost\n::1 localhost\n");
  writeFile(root + "/etc/nsswitch.conf", "passwd: files\ngroup: files\nhosts: files dns\n");
  std::string servers;
  for (auto& s : c.nameServers) servers += "nameserver " + s + "\n";
  writeFile(root + "/etc/resolv.conf", servers);
  empty(root + "/tmp");
  forgetSharedMemory(root);
  makeFolders(root + "/tmp/.X11-unix/");
}

std::vector<std::string> startArguments() {
  // The client would like to replace its own files and start itself again. That is the installer's task.
  return {std::string(kClient) + "/steamrtarm64/steam", "-dev", "-skipinitialbootstrap", "-noverifyfiles", "-nobootstrapupdate", "-norepairfiles", "-inhibitbootstrap"};
}

std::vector<std::string> environment() {
  const std::string mesa = "/opt/mesa/usr/lib/aarch64-linux-gnu";
  return {"PATH=/usr/bin:/bin", "HOME=/home/steam", "USER=steam", "LANG=C", "DISPLAY=:0", "LIBGL_ALWAYS_SOFTWARE=1", "LIBGL_DRIVERS_PATH=" + mesa + "/dri",
          "LD_LIBRARY_PATH=" + mesa + ":" + kClient + "/steamrtarm64"};
}

}  // namespace monarch_steam
