// Shared by the parts of the runtime, not by recompiled code.
#pragma once
#include <signal.h>
#include <time.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "guest_state.h"

namespace monarch_runtime {

// A thread of the x86 program. Every one runs on its own native thread.
struct RobustList { uint64_t next; int64_t toLock; uint64_t pending; };  // struct robust_list_head of Linux

struct Thread {
  GuestState state;
  uint64_t exitPlace[MONARCH_PLACE_WORDS];  // where the native thread continues after the x86 thread ends
  uint32_t* clearTid = nullptr;  // CLONE_CHILD_CLEARTID: zeroed and woken at the end
  RobustList* locks = nullptr;  // set_robust_list: the locks to release if the thread ends with them
  bool isMain = false;
  stack_t altStack = {nullptr, SS_DISABLE, 0};
  uint8_t* signalStacks = nullptr;
  int signalDepth = 0;           // x86 signal handlers that are running
  stack_t hostAltStack = {nullptr, SS_DISABLE, 0};  // what the native thread had before
};
extern thread_local Thread* t_thread;

// Signal handlers of the program get an x86 stack each. Their ARM code runs on the stack
// of the thread or, inside an Android app, on the alternate one, which is small there.
constexpr size_t kSignalStack = 128 << 10, kSignalDepth = 8, kHostSignalStack = 512 << 10, kSignalStacks = kSignalStack * kSignalDepth + kHostSignalStack;
bool prepareThread(Thread&);     // allocates the signal stacks
void enterThread(Thread&);       // makes this native thread the one of the x86 thread
void leaveThread(Thread&);
void releaseThread(Thread&);
void enterProgram();             // before its first thread runs

[[noreturn]] void fail(const char* what, uint64_t address);

// ---- modules
void addModule(MonarchModule*);                         // after `base` has been set
MonarchModule* findModule(uint64_t address);
void setModuleDirectory(const std::string&, const std::string& ready = {});  // ready: files that came with the app
const std::string& moduleDirectory();
MonarchModule* moduleForFile(int fd, const char* name);  // null: this file was not recompiled
// Called when the program jumps to code of `file` that was not translated: makes <hash>.more-<address>.so in the
// module directory. False if it cannot. Null: the program ends there.
extern bool (*g_translate)(const std::string& file, uint64_t address);
// Adds what the functions of drafts have executed so far to <hash>.counts beside each module,
// for busyFunctions() in compiler/install.cpp. Without a draft there is nothing to write.
void writeCounts();

// ---- faults
// Caused by the code that was running, not sent by somebody.
inline bool isFault(int signal, const siginfo_t* i) {
  return i->si_code > 0 && (signal == SIGSEGV || signal == SIGBUS || signal == SIGILL || signal == SIGFPE || signal == SIGTRAP);
}
bool repairMisaligned(int signal, void* context);
void reportFault(int signal, siginfo_t*, void* context);
void showCallers();  // prints who called this, also through recompiled code
void installFaultHandler();

// ---- setjmp
extern "C" [[noreturn]] void monarch_setjmp_resume(uint64_t* place);

// System call without errno: returns -error like the kernel.
inline int64_t hostCall(long nr, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0, uint64_t e = 0, uint64_t f = 0) {
#ifdef __aarch64__
  register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f;
  register uint64_t x8 __asm__("x8") = uint64_t(nr);
  __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory", "cc");
  return int64_t(x0);
#else
  (void)nr, (void)a, (void)b, (void)c, (void)d, (void)e, (void)f;
  return -38;
#endif
}

// ---- bridges to native libraries (bridge/)
// The program calls them through a small x86 library of the same name, which uses
// system call numbers from kBridgeCalls on: number of the bridge << 16 | function.
// `arguments` lies on the stack of the program.
constexpr uint64_t kBridgeCalls = 0x4d000000;
using Bridge = uint64_t (*)(uint32_t function, const uint64_t* arguments);
enum : uint32_t { kVulkanBridge = 1, kSoundBridge, kBridgeCount };
extern Bridge g_bridges[kBridgeCount];  // null: not part of this build
// Makes the program's connections to an X server (bridge/x11). Null: they go to the system's.
extern int (*g_connectToDisplay)();
// Stops the clock of the program, for the time that its window is away: a thread that asks for the time waits, and
// afterwards does not notice. Else a game that watches its own threads takes the one that waits for the window for
// dead, and stops itself. The time of day goes on. One thread at a time.
void stopClock(bool stop);
int64_t readClock(clockid_t, timespec*);  // clock_gettime() of the program
// A moment of the program's clock for the kernel. `place` is for the result; null stays null.
const timespec* systemTime(clockid_t, const timespec*, timespec& place);
// Shared memory of the program by its number, for that server. Null: no such number.
std::shared_ptr<uint8_t> sharedMemory(int id, size_t& size);
int64_t sharedMemoryCall(long nr, uint64_t a, uint64_t b, uint64_t c);  // shmget() and its family
// A game beside Steam's client gets the name of the client's folder in MONARCH_STEAM. Files that both share
// are there. Null: `path` is not one of them. The result lasts until the next call.
const char* pathInSteam(const char* path);
// The calls through which it meets the client, with the numbers of ARM64. openat: the kernel said EACCES.
int64_t steamCall(long nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
// A device file that only the program sees (bridge/gamepad). Null: there is none.
struct Device {
  const char* path;
  uint64_t number;                                   // what stat() says as st_rdev
  int (*open)(int flags);                            // a descriptor or -errno
  bool (*owns)(int fd);                              // whether the descriptor came from open()
  int64_t (*control)(uint32_t request, void* argument);  // ioctl(): the result or -errno
};
extern const Device* g_gamepad;
// Runs a function of the program on the current thread, on the stack below `stack`.
uint64_t callProgram(uint64_t function, uint64_t stack, int argc, const uint64_t* argv);

// ---- programs
extern void (*g_onFault)();  // called while a fault is reported; null: not wanted
extern void (*g_onExit)(int code);  // called before the program ends the process; null: not wanted
extern void (*g_onMissingLibrary)(const char* name);  // its loader found this one nowhere; null: not wanted
struct Program {
  std::string path;       // what /proc/self/exe has to say
  uint64_t entry = 0;     // of the system loader (or of a static program)
  uint64_t stack = 0;     // initial rsp
};
extern Program g_program;
// Android has no x86 libraries where a Linux program looks for them. Absolute
// paths that exist below the directory MONARCH_ROOT are taken from there. Libraries
// in the subdirectory `bridge` of the module directory replace all of that name.
// Null: use the path as it is. The result lasts until the next call.
const char* pathInRoot(const char* path);
// Keeps the low addresses free until loadProgram: others in this process would take them meanwhile.
void keepLowAddresses();
// Throws if others have taken the addresses of a program without -pie. Only then waiting for its translation makes no sense.
void checkAddresses(const std::string& path);
void loadProgram(const std::string& path, int argc, char** argv, char** envp);
[[noreturn]] void runProgram();

}  // namespace monarch_runtime
