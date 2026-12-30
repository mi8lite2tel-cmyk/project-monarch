#pragma once
#include <cstddef>
#include <functional>

namespace monarch {

// Runs task(0) to task(count - 1) on several threads. An exception of one of them ends it all.
void parallel(unsigned jobs, size_t count, const std::function<void(size_t)>& task);

}  // namespace monarch
