// The addresses that programs without -pie are linked for.
#pragma once
#include <cstdint>

namespace monarch_runtime {

constexpr uint64_t kLowest = 0x200000, kHighest = 0x12000000;
// Set if they were reserved before anything else in this process could take them (android/low).
constexpr char kLowIsKept[] = "MONARCH_LOW_IS_KEPT";

}  // namespace monarch_runtime
