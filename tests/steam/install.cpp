// The installer of the Steam client with files that were loaded before.
// Usage: install <folder with the files, without the hashes at the end of their names> <monarch-host> <root of the app> [<break off after so many bytes>]
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

#include "../../steam/archive.h"
#include "../../steam/install.h"

int main(int argc, char** argv) try {
  if (argc < 4) return 2;
  const std::string from = argv[1], host = argv[2], root = argv[3];
  std::atomic<int64_t> allowed = argc > 4 ? atoll(argv[4]) : INT64_MAX;
  std::atomic<int> requests = 0, part = -1;
  const monarch_steam::Tools tools{
      [&](const std::string& url, uint64_t at, const std::function<void(const void*, size_t)>& take) {
        std::string name = url.substr(url.rfind('/') + 1);
        if (const size_t end = name.find(".zip."); end != name.npos) name.resize(end + 4);
        const monarch_steam::Mapped file(from + "/" + name);
        requests++;
        for (std::string_view rest = file.bytes().substr(at); !rest.empty();) {
          const size_t n = std::min<size_t>(rest.size(), 100'000);
          if ((allowed -= int64_t(n)) < 0) _exit(9);
          take(rest.data(), n);
          rest.remove_prefix(n);
        }
      },
      [&](const std::vector<std::string>& arguments) {
        std::vector<char*> all{const_cast<char*>(host.c_str()), const_cast<char*>(root.c_str())};
        for (auto& a : arguments) all.push_back(const_cast<char*>(a.c_str()));
        all.push_back(nullptr);
        char path[] = "PATH=/usr/bin";
        char* environment[] = {path, nullptr};
        const pid_t child = fork();
        if (!child) { execve(all[0], all.data(), environment); _exit(127); }
        int status = 0;
        waitpid(child, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
      },
      [&](double done) { if (const int p = int(done * 20); part.exchange(p) < p) printf("%d%%\n", 5 * p), fflush(stdout); }};
  const auto began = std::chrono::steady_clock::now();
  install(root, tools);
  monarch_steam::describeComputer(root, {getuid(), {"10.0.2.3"}});
  printf("installed after %d requests, %.0f s\n", requests.load(), std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
} catch (std::exception& e) {
  printf("%s\n", e.what());
  return 1;
}
