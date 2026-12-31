// Stands in for a version of Monarch that says which one it is.
#include <android/native_activity.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

extern "C" void ANativeActivity_onCreate(ANativeActivity* activity, void*, size_t) {
  std::string file;
  std::getline(std::ifstream(std::string(getenv("MONARCH_UPDATE")) + "/game/files"), file);
  printf("version " VERSION " runs, files %s, %s\n", file.c_str(), getenv("MONARCH_NOTE"));
  fflush(stdout);
  if (FAILS) abort();
  activity->callbacks->onResume = [](ANativeActivity*) { puts("resumed"), fflush(stdout); };
}
