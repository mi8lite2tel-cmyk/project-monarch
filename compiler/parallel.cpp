#include "parallel.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <llvm/Support/thread.h>  // relies on <utility>

namespace monarch {

void parallel(unsigned jobs, size_t count, const std::function<void(size_t)>& task) {
  std::atomic<size_t> next{0};
  std::mutex mu;
  std::string failure;
  auto worker = [&] {
    try {
      for (size_t n; (n = next++) < count;) task(n);
    } catch (std::exception& e) {
      std::lock_guard g(mu);
      if (failure.empty()) failure = e.what();
      next = count;
    }
  };
  std::vector<llvm::thread> pool;
  constexpr unsigned kStack = 8 << 20;  // LLVM recurses deeply, and Android gives a thread 1 MB
  for (size_t i = 0; i < std::min<size_t>(jobs, count); i++) pool.emplace_back(std::optional(kStack), worker);
  for (auto& t : pool) t.join();
  if (!failure.empty()) throw std::runtime_error(failure);
}

}  // namespace monarch
