// Loads files with android/web.cpp in a Java of the computer: java.net is the same on a phone.
// Usage: web <address of the test's server> <file that it serves>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "../../android/web.h"

int main(int, char** argv) {
  JavaVM* vm;
  JNIEnv* e;
  JavaVMInitArgs arguments{JNI_VERSION_1_6, 0, nullptr, JNI_FALSE};
  if (JNI_CreateJavaVM(&vm, reinterpret_cast<void**>(&e), &arguments)) return puts("no Java"), 1;
  const std::string server = argv[1];
  std::ifstream f(argv[2], std::ios::binary);
  const std::string want{std::istreambuf_iterator<char>(f), {}};
  int failed = 0;
  auto load = [&](const std::string& name, uint64_t from) {
    std::string got;
    try {
      monarch_app::load(vm, server + name, from, [&](const void* p, size_t n) { got.append(static_cast<const char*>(p), n); });
    } catch (std::exception& e) { return "[" + got + "] " + e.what(); }
    return got;
  };
  auto expect = [&](const char* what, bool good, const std::string& got) { if (!good) printf("%s: %.300s\n", what, got.c_str()), failed = 1; };
  auto fails = [&](const char* what, const std::string& name, uint64_t from, const char* with) {
    const std::string got = load(name, from);
    expect(what, got.find(with) != got.npos, got.substr(0, 200) + " ... " + got.substr(got.size() - std::min<size_t>(got.size(), 200)));
  };
  std::thread others[4];
  for (auto& t : others) t = std::thread([&] { expect("a whole file", load("/file", 0) == want, "differs"); expect("the rest of a file", load("/file", 1'000'000) == want.substr(1'000'000), "differs"); });
  for (auto& t : others) t.join();
  fails("no file", "/none", 0, "the server answers 404");
  fails("a server that knows no parts", "/whole", 5, "the server answers 200");
  fails("a broken connection", "/broken", 0, "the connection broke off");
  try {
    monarch_app::load(vm, "http://127.0.0.1:1/", 0, [](const void*, size_t) {});
    expect("no server", false, "no error");
  } catch (std::exception& e) { expect("no server", std::string(e.what()).find("ConnectException") != std::string::npos, e.what()); }
  if (!failed) puts("web: files come whole or in part, and errors have a text");
  fflush(stdout);
  _Exit(failed);
}
