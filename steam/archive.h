#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace monarch_steam {

// A file in memory. Throws if it cannot be opened.
class Mapped {
 public:
  explicit Mapped(const std::string& path);
  ~Mapped();
  Mapped(const Mapped&) = delete;
  Mapped& operator=(const Mapped&) = delete;
  std::string_view bytes() const { return {static_cast<const char*>(data_), size_}; }

 private:
  void* data_ = nullptr;
  size_t size_ = 0;
};

void makeFolders(const std::string& path);  // all that the file needs
void writeFile(const std::string& path, std::string_view bytes);

// Unpacks a package of Steam. They are made on Windows: names may have backslashes, and some
// files are links whose target stands where the content would be.
void unzip(const std::string& file, const std::string& to);
// The part `data.tar.*` of a Debian package.
std::string_view debianData(std::string_view package);
std::string gunzip(std::string_view bytes);

}  // namespace monarch_steam
