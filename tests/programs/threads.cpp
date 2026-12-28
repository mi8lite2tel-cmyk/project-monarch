// Threads, their private variables, locks, conditions and atomics.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <mutex>
#include <pthread.h>
#include <queue>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <string>
#include <thread>
#include <vector>

#include "watch.h"

thread_local int counter = 100;
thread_local std::string label = "fresh";

struct Channel {
  std::mutex m;
  std::condition_variable ready;
  std::queue<int> items;
  bool closed = false;
  void put(int v) { { std::lock_guard l(m); items.push(v); } ready.notify_one(); }
  bool take(int& v) {
    std::unique_lock l(m);
    ready.wait(l, [&] { return !items.empty() || closed; });
    if (items.empty()) return false;
    v = items.front(); items.pop();
    return true;
  }
  void close() { { std::lock_guard l(m); closed = true; } ready.notify_all(); }
};

// Dekker's algorithm works on x86 with one mfence and fails when stores and loads change places.
std::atomic<int> want[2], turn;
long shared = 0;
void dekker(int me) {
  for (int i = 0; i < 20000; i++) {
    want[me].store(1, std::memory_order_seq_cst);
    while (want[!me].load(std::memory_order_seq_cst)) {
      if (turn.load(std::memory_order_relaxed) != me) {
        want[me].store(0, std::memory_order_relaxed);
        while (turn.load(std::memory_order_relaxed) != me) std::this_thread::yield();
        want[me].store(1, std::memory_order_seq_cst);
      }
    }
    shared++;
    turn.store(!me, std::memory_order_relaxed);
    want[me].store(0, std::memory_order_release);
  }
}

pthread_key_t key;
void* early(void* p) {
  pthread_setspecific(key, p);
  struct Guard { ~Guard() { puts("cleanup on pthread_exit"); } } g;
  pthread_exit(reinterpret_cast<void*>(77));
}

// A thread without the help of the C library: the system call is inside a function that uses rbx, rbp and r12-r15.
void clones(void* p) {
  alignas(16) static char stack[1 << 16];
  auto* steps = static_cast<std::atomic<long>*>(p);
  long mine = use_registers(3);
  long number = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM;
  register long parent __asm__("rdx") = 0, child __asm__("r10") = 0, tls __asm__("r8") = 0;
  __asm__ volatile("mov $56, %%eax\n syscall\n test %%rax, %%rax\n jnz 1f\n lock incq (%[steps])\n mov $60, %%eax\n xor %%edi, %%edi\n syscall\n 1:"
                   : "+D"(number) : "S"(stack + sizeof stack), "r"(parent), "r"(child), "r"(tls), [steps] "r"(steps) : "rax", "rcx", "r11", "memory");
  while (!steps->load()) {}
  steps->fetch_add(mine != 0);
}

// Threads that end while they hold locks: the next owner has to hear about it.
void abandonedLocks() {
  struct { void* next; long toLock; void* pending; }* list = nullptr;
  size_t size = 0;
  long error = syscall(SYS_get_robust_list, 0, &list, &size);
  printf("list of locks: %ld, %zu bytes, %s\n", error, size, list && list->next == list && list->toLock == -32 ? "empty" : "wrong");
  pthread_mutexattr_t kind;
  pthread_mutexattr_init(&kind);
  pthread_mutexattr_setrobust(&kind, PTHREAD_MUTEX_ROBUST);
  pthread_mutex_t locks[3];
  for (auto& l : locks) pthread_mutex_init(&l, &kind);
  std::atomic<int> state{0};
  std::thread owner([&] {
    for (auto& l : locks) pthread_mutex_lock(&l);
    pthread_mutex_unlock(&locks[1]);
    state = 1;
    while (state != 2) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // the other one waits in the kernel by now
  });
  while (state != 1) std::this_thread::yield();
  std::thread waiter([&] {
    state = 2;
    int r = pthread_mutex_lock(&locks[0]);
    printf("waited for a lock whose owner ended: %s\n", r == EOWNERDEAD ? "told so" : "not told");
    pthread_mutex_consistent(&locks[0]);
    pthread_mutex_unlock(&locks[0]);
  });
  owner.join(); waiter.join();
  int second = pthread_mutex_lock(&locks[1]), third = pthread_mutex_trylock(&locks[2]);
  printf("the unlocked one %d, the other one %s\n", second, third == EOWNERDEAD ? "told so" : "not told");
  pthread_mutex_consistent(&locks[2]);
  for (int i : {1, 2}) pthread_mutex_unlock(&locks[i]);
  int again = 0;
  for (auto& l : locks) again += pthread_mutex_lock(&l) == 0;
  printf("%d of 3 can be used again\n", again);
  for (auto& l : locks) pthread_mutex_unlock(&l);
}

int main() {
  abandonedLocks();
  std::atomic<long> steps{0};
  int changed = watch(clones, &steps, 100);
  printf("thread started below assembly: %ld, %d registers changed\n", steps.load(), changed);
  Channel c;
  std::atomic<long> total{0};
  std::vector<std::thread> pool;
  for (int t = 0; t < 4; t++)
    pool.emplace_back([&, t] {
      label = "worker " + std::to_string(t);
      int v;
      while (c.take(v)) { counter += v; total += v; }
      if (counter < 100 || label != "worker " + std::to_string(t)) puts("thread variables are mixed up");
    });
  for (int i = 0; i < 5000; i++) c.put(i);
  c.close();
  for (auto& t : pool) t.join();
  printf("sum %ld, main still has %d %s\n", total.load(), counter, label.c_str());

  std::thread a(dekker, 0), b(dekker, 1);
  a.join(); b.join();
  printf("dekker %ld\n", shared);

  auto f = std::async(std::launch::async, [] { return std::string("async result"); });
  puts(f.get().c_str());
  auto bad = std::async(std::launch::async, []() -> int { throw std::runtime_error("from another thread"); });
  try { bad.get(); } catch (const std::exception& e) { puts(e.what()); }

  pthread_key_create(&key, [](void* p) { printf("key destructor %s\n", static_cast<char*>(p)); });
  pthread_t t;
  void* result;
  static char value[] = "value";
  pthread_create(&t, nullptr, early, value);
  pthread_join(t, &result);
  printf("exit code %ld\n", reinterpret_cast<long>(result));

  std::timed_mutex tm;
  tm.lock();
  auto start = std::chrono::steady_clock::now();
  std::thread w([&] { printf("timed lock %d\n", tm.try_lock_for(std::chrono::milliseconds(50))); });
  w.join();
  auto took = std::chrono::steady_clock::now() - start;
  printf("waited %s\n", took >= std::chrono::milliseconds(45) && took < std::chrono::seconds(5) ? "about right" : "wrong");
  static std::once_flag once;
  std::vector<std::thread> many;
  std::atomic<int> runs{0};
  for (int i = 0; i < 50; i++) many.emplace_back([&] { std::call_once(once, [&] { runs++; }); });
  for (auto& x : many) x.join();
  printf("once %d\n", runs.load());
}
