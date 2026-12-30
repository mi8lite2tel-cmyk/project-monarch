#include "archive.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace monarch_steam {
namespace {

[[noreturn]] void failed(const std::string& what) { throw std::runtime_error(what + ": " + strerror(errno)); }

struct File {
  int fd;
  explicit File(const std::string& path) {
    unlink(path.c_str());  // it may be a link
    fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) failed("cannot write " + path);
  }
  ~File() { close(fd); }
  void add(const char* p, size_t size) {
    for (ssize_t n; size; p += n, size -= size_t(n)) if ((n = write(fd, p, size)) < 0) { if (errno == EINTR) n = 0; else failed("cannot write"); }
  }
};

// Inflates all of `in` and gives the pieces to `take`. `window`: see inflateInit2.
void inflateAll(std::string_view in, int window, auto take) {
  z_stream z{};
  if (inflateInit2(&z, window) != Z_OK) throw std::runtime_error("zlib does not start");
  std::vector<char> out(1 << 18);
  z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  z.avail_in = uInt(in.size());
  int result;
  do {
    z.next_out = reinterpret_cast<Bytef*>(out.data());
    z.avail_out = uInt(out.size());
    result = inflate(&z, Z_NO_FLUSH);
    if (result != Z_OK && result != Z_STREAM_END) { inflateEnd(&z); throw std::runtime_error("a packed file is damaged"); }
    try { take(out.data(), out.size() - z.avail_out); } catch (...) { inflateEnd(&z); throw; }
  } while (result != Z_STREAM_END);
  inflateEnd(&z);
}

}  // namespace

Mapped::Mapped(const std::string& path) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  struct stat s;
  if (fd < 0 || fstat(fd, &s)) failed("cannot open " + path);
  size_ = size_t(s.st_size);
  if (size_) data_ = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (data_ == MAP_FAILED) failed("cannot read " + path);
}
Mapped::~Mapped() { if (data_) munmap(data_, size_); }

void makeFolders(const std::string& path) {
  for (size_t at = path.find('/', 1); at != std::string::npos; at = path.find('/', at + 1)) mkdir(path.substr(0, at).c_str(), 0700);
}

void writeFile(const std::string& path, std::string_view bytes) {
  makeFolders(path);
  File(path).add(bytes.data(), bytes.size());
}

void unzip(const std::string& file, const std::string& to) {
  const Mapped mapped(file);
  const std::string_view zip = mapped.bytes();
  auto damaged = [&] { return std::runtime_error(file + " is damaged"); };
  auto piece = [&](size_t at, size_t size) { if (at > zip.size() || size > zip.size() - at) throw damaged(); return zip.substr(at, size); };
  auto number = [&](size_t at, int bytes) { uint32_t v = 0; memcpy(&v, piece(at, size_t(bytes)).data(), size_t(bytes)); return v; };
  constexpr size_t kEnd = 22;
  const size_t end = zip.rfind("PK\5\6");
  if (end == zip.npos || zip.size() - end < kEnd) throw damaged();
  size_t at = number(end + 16, 4);
  for (uint32_t left = number(end + 10, 2); left; left--) {
    if (piece(at, 46).substr(0, 4) != "PK\1\2") throw damaged();
    const uint32_t method = number(at + 10, 2), check = number(at + 16, 4), packed = number(at + 20, 4), size = number(at + 24, 4), nameSize = number(at + 28, 2), kind = number(at + 38, 4) >> 28, start = number(at + 42, 4);
    std::string name(piece(at + 46, nameSize));
    at += 46 + nameSize + number(at + 30, 2) + number(at + 32, 2);
    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.empty() || name[0] == '/' || ("/" + name + "/").find("/../") != name.npos) throw std::runtime_error(file + " names a file outside: " + name);
    const std::string path = to + "/" + name;
    makeFolders(path);
    if (name.back() == '/' || kind == 4) { mkdir(path.c_str(), 0700); continue; }
    if (piece(start, 30).substr(0, 4) != "PK\3\4") throw damaged();
    const std::string_view content = piece(start + 30 + number(start + 26, 2) + number(start + 28, 2), packed);
    if (method != 0 && method != 8) throw std::runtime_error(file + " is packed in an unknown way");
    if (kind == 10) {
      std::string target;
      if (method) inflateAll(content, -15, [&](const char* p, size_t n) { target.append(p, n); });
      else target = content;
      unlink(path.c_str());
      if (symlink(target.c_str(), path.c_str())) failed("cannot make the link " + path);
      continue;
    }
    File out(path);
    uLong sum = crc32(0, nullptr, 0);
    size_t got = 0;
    auto take = [&](const char* p, size_t n) {
      // The packages do not tell which files are programs.
      if (!got && n >= 4 && (!memcmp(p, "\177ELF", 4) || !memcmp(p, "#!", 2))) fchmod(out.fd, 0700);
      sum = crc32(sum, reinterpret_cast<const Bytef*>(p), uInt(n)); got += n; out.add(p, n);
    };
    if (method) inflateAll(content, -15, take);
    else take(content.data(), content.size());
    if (got != size || sum != check) throw damaged();
  }
}

std::string_view debianData(std::string_view package) {
  constexpr size_t kHead = 60;
  if (package.substr(0, 8) != "!<arch>\n") throw std::runtime_error("not a Debian package");
  for (size_t at = 8; package.size() - at >= kHead;) {
    const std::string_view head = package.substr(at, kHead);
    const size_t size = strtoul(std::string(head.substr(48, 10)).c_str(), nullptr, 10);
    if (size > package.size() - at - kHead) break;
    if (head.starts_with("data.tar")) return package.substr(at + kHead, size);
    at += kHead + size + size % 2;
    if (at > package.size()) break;
  }
  throw std::runtime_error("a Debian package is damaged");
}

std::string gunzip(std::string_view bytes) {
  std::string s;
  inflateAll(bytes, 31, [&](const char* p, size_t n) { s.append(p, n); });
  return s;
}

}  // namespace monarch_steam
