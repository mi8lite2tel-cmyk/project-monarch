// One start of the app, as far as its logs go. Usage: logs <data folder> <step>...
// game: a game has ended and next.txt is its log. play: a game has started and next.txt is its log so far. end: it has ended well. log: the key Log. share: the window is there. press <button>. expect <text>: waits
// until the app has said it. still: nothing more happens for a while.
#include "../../android/logs.h"

#include <android/asset_manager.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <poll.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

struct AAssetManager { std::string folder; };
struct AAsset { FILE* f; };
AAsset* AAssetManager_open(AAssetManager* m, const char* name, int) {
  FILE* f = fopen((m->folder + "/" + name).c_str(), "rb");
  return f ? new AAsset{f} : nullptr;
}
int AAsset_read(AAsset* a, void* to, size_t size) { return int(fread(to, 1, size, a->f)); }
off64_t AAsset_getLength64(AAsset* a) {
  fseek(a->f, 0, SEEK_END);
  const long n = ftell(a->f);
  rewind(a->f);
  return n;
}
void AAsset_close(AAsset* a) { fclose(a->f); delete a; }

namespace {
int g_fd = -1;
ALooper_callbackFunc g_call;
void* g_data;

void turn(int ms) {
  pollfd p{g_fd, POLLIN, 0};
  if (poll(&p, 1, ms) > 0 && g_fd >= 0) g_call(g_fd, ALOOPER_EVENT_INPUT, g_data);
}
}  // namespace
int ALooper_addFd(ALooper*, int fd, int, int, ALooper_callbackFunc call, void* data) { return g_fd = fd, g_call = call, g_data = data, 1; }

int main(int argc, char** argv) {
  JavaVM* vm;
  JNIEnv* e;
  JavaVMOption classes{const_cast<char*>("-Djava.class.path=classes"), nullptr};
  JavaVMInitArgs arguments{JNI_VERSION_1_6, 1, &classes, JNI_FALSE};
  if (JNI_CreateJavaVM(&vm, reinterpret_cast<void**>(&e), &arguments)) return puts("no Java"), 1;
  FILE* const out = fdopen(dup(1), "w");
  jclass type = e->FindClass("android/content/Context");
  const std::string folder = argv[1];
  AAssetManager assets{folder + "/assets"};
  ANativeActivity a{};
  a.vm = vm;
  a.env = e;
  a.clazz = e->NewGlobalRef(e->NewObject(type, e->GetMethodID(type, "<init>", "()V")));
  a.internalDataPath = folder.c_str();
  a.assetManager = &assets;
  monarch_app::beginLog(&a, nullptr, folder, false);
  for (int i = 2; i < argc; i++) {
    const std::string step = argv[i];
    if (step == "play") {
      rename((folder + "/next.txt").c_str(), (folder + "/game/log.txt").c_str());
      monarch_app::watchGameLog();
    }
    else if (step == "end") {
      std::ofstream(folder + "/game/log.txt", std::ios::app) << monarch_app::kEnded << "0\n";
      std::thread(monarch_app::sendGameLog).detach();
    }
    else if (step == "game") {
      rename((folder + "/next.txt").c_str(), (folder + "/game/log.txt").c_str());
      std::thread(monarch_app::sendGameLog).detach();
    }
    else if (step == "log") monarch_app::offerLog();
    else if (step == "share") { if (!monarch_app::shareBrokenLog()) return fputs("nothing to share\n", out), 1; }
    else if (step == "still") { for (int n = 0; n < 25; n++) turn(100); }
    else if (step.starts_with("press ")) {
      jclass dialog = e->FindClass("android/app/AlertDialog");
      e->CallStaticVoidMethod(dialog, e->GetStaticMethodID(dialog, "press", "(I)V"), jint(atoi(step.c_str() + 6)));
    } else if (step.starts_with("expect ")) {
      bool said = false;
      for (int n = 0; !said && n < 100; n++) {
        turn(100);
        std::ifstream f(folder + "/log.txt", std::ios::binary);
        said = std::string(std::istreambuf_iterator<char>(f), {}).find(step.substr(7)) != std::string::npos;
      }
      if (!said) { fprintf(out, "never said: %s\n", step.c_str() + 7), fflush(out); _Exit(1); }
    }
    if (e->ExceptionCheck()) { e->ExceptionDescribe(); fputs("an exception\n", out), fflush(out); _Exit(1); }
  }
  fflush(nullptr);
  _Exit(0);
}
