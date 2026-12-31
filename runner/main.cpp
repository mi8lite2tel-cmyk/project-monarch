// monarch-run: starts a recompiled x86-64 program on ARM64 Linux.
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>

#include "../bridge/gamepad/gamepad.h"
#include "../bridge/x11/server.h"
#include "../runtime/internal.h"

int main(int argc, char** argv) try {
  if (argc < 3) {
    fputs("usage: monarch-run <directory with recompiled files> <x86-64 program> [arguments]\n", stderr);
    return 2;
  }
  if (const char* screen = getenv("MONARCH_SCREEN")) {  // no X server needed: bridge/x11 is one
    monarch_x11::startInDirectory(screen, monarch_runtime::sharedMemory);
    monarch_runtime::g_connectToDisplay = monarch_x11::connect;
    setenv("DISPLAY", ":0", 1);
    monarch_gamepad::plugIn();
    setenv("SDL_JOYSTICK_DEVICE", monarch_gamepad::kPath, 0);
  }
  monarch_runtime::setModuleDirectory(argv[1]);
  monarch_runtime::g_onMissingLibrary = [](const char* name) { fprintf(stderr, "monarch: the program looked for %s, which is not there\n", name); };
  if (getenv("MONARCH_TRANSLATE"))  // a command, it gets the file and the address
    monarch_runtime::g_translate = [](const std::string& file, uint64_t address) {
      char number[24];
      snprintf(number, sizeof number, "%llx", static_cast<unsigned long long>(address));
      const pid_t child = fork();
      if (!child) unsetenv("LD_PRELOAD"), execl("/bin/sh", "sh", "-c", (getenv("MONARCH_TRANSLATE") + std::string(" \"$0\" \"$1\"")).c_str(), file.c_str(), number, nullptr), _exit(127);
      int status = -1;
      return child > 0 && waitpid(child, &status, 0) == child && status == 0;
    };
  monarch_runtime::loadProgram(argv[2], argc - 2, argv + 2, environ);
  monarch_runtime::runProgram();
} catch (std::exception& e) {
  fprintf(stderr, "monarch-run: %s\n", e.what());
  return 1;
}
