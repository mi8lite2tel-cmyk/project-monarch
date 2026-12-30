// Games for x86-64: Steam starts them like any program, but the app has to run them.
#pragma once
#include <stdint.h>

// What goes over the socket kGameSocket. First this, then `bytes` bytes of texts, each with a zero at its
// end: the folder, the program, the arguments, the variables. The answer is the exit code as int32_t.
struct monarch_game_request {
  uint32_t magic;
  int32_t process;  // the one that stands for the game: when it ends, the game has to end too
  uint32_t arguments, variables, bytes;
};
constexpr uint32_t kGameRequest = 0x3147474d;  // "MGG1"
constexpr char kGameSocket[] = "/run/monarch-games";

#ifndef MONARCH_APP
namespace host {
// Gives the program to the app and ends with the exit code of the game.
[[noreturn]] void handOver(const char* program, char* const* arguments, char* const* environment);
}
#endif
