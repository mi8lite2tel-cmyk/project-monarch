/* Prints what a game gets from SDL: the mouse as a 3D game reads it for its camera
   (relative mode) and the gamepad. Like many games it wants to know about its own crashes,
   which must not get in the way of the app around it. The Escape key makes one. */
#include <SDL.h>
#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t told;
static volatile int* volatile nowhere;
static int deep(int n) { volatile int a[8]; a[n % 8] = n; return n ? deep(n - 1) + a[n % 8] : 0; }
static void crashed(int n) { printf("crashed with signal %d, sum %d\n", n, deep(500)); fflush(stdout); _exit(3); }
static void tell(int n) { told = n; }

/* The clock that a game measures its threads with, and a wait until a moment of that clock. */
static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static void timed(void) {
  static double last;
  static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t c;
  pthread_condattr_t a;
  pthread_condattr_init(&a);
  pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
  pthread_cond_init(&c, &a);
  struct timespec until;
  clock_gettime(CLOCK_MONOTONIC, &until);
  if ((until.tv_nsec += 300000000) >= 1000000000) until.tv_nsec -= 1000000000, until.tv_sec++;
  const double from = seconds();
  pthread_mutex_lock(&m);
  while (!pthread_cond_timedwait(&c, &m, &until));
  pthread_mutex_unlock(&m);
  const double to = seconds();
  printf("time: %s, waited %s\n", !last || from - last < 3 ? "nothing missed" : "a long time has gone by", to - from > 0.29 && to - from < 2 ? "well" : "badly");
  last = to;
}

/* The way of SDL 2.0.12, which does not start without this library. */
static void* library;
#define CALL(type, name, ...) ((type(*)())dlsym(library, "udev_" #name))(__VA_ARGS__)
static void devices(void) {
  library = dlopen("libudev.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!library) { printf("%s\n", dlerror()); return; }
  void* udev = CALL(void*, new);
  void* news = CALL(void*, monitor_new_from_netlink, udev, "udev");
  CALL(int, monitor_filter_add_match_subsystem_devtype, news, "input", NULL);
  CALL(int, monitor_filter_add_match_subsystem_devtype, news, "sound", NULL);
  struct pollfd wait = {CALL(int, monitor_enable_receiving, news) ? -1 : CALL(int, monitor_get_fd, news), POLLIN, 0};
  printf("news about devices: %d\n", poll(&wait, 1, 0));
  for (int i = 0; i < 2; i++) {
    void* all = CALL(void*, enumerate_new, udev);
    CALL(int, enumerate_add_match_subsystem, all, i ? "sound" : "input");
    CALL(int, enumerate_scan_devices, all);
    int count = 0;
    for (void* e = CALL(void*, enumerate_get_list_entry, all); e; e = CALL(void*, list_entry_get_next, e), count++) {
      void* device = CALL(void*, device_new_from_syspath, udev, CALL(const char*, list_entry_get_name, e));
      struct stat s;
      const char* node = CALL(const char*, device_get_devnode, device);
      printf("%s %s, joystick %s, %s\n", CALL(const char*, device_get_subsystem, device), node, CALL(const char*, device_get_property_value, device, "ID_INPUT_JOYSTICK"),
             !stat(node, &s) && s.st_rdev == CALL(dev_t, device_get_devnum, device) ? "is there" : "is another one");
      CALL(void*, device_unref, device);
    }
    printf("%d devices for %s\n", count, i ? "sound" : "input");
    CALL(void*, enumerate_unref, all);
  }
  CALL(void*, monitor_unref, news);
  CALL(void*, unref, udev);
}

int main(void) {
  signal(SIGSEGV, crashed);
  signal(SIGUSR2, tell);
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, NULL);
  kill(getpid(), SIGUSR2);  /* to the process: any of its threads may get it */
  for (int i = 0; i < 1000 && !told; i++) usleep(1000);
  printf("told by signal %d\n", (int)told);

  devices();
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER)) return printf("SDL: %s\n", SDL_GetError()), 1;
  SDL_Window* window = SDL_CreateWindow("player", 0, 0, 640, 360, SDL_WINDOW_SHOWN);
  if (!window) return printf("window: %s\n", SDL_GetError()), 1;
  SDL_FillRect(SDL_GetWindowSurface(window), NULL, 0x204060);
  SDL_UpdateWindowSurface(window);

  printf("gamepads: %d\n", SDL_NumJoysticks());
  SDL_GameController* pad = SDL_NumJoysticks() ? SDL_GameControllerOpen(0) : NULL;
  if (pad) printf("known as \"%s\", %04x:%04x\n", SDL_GameControllerName(pad), SDL_GameControllerGetVendor(pad), SDL_GameControllerGetProduct(pad));

  int x = 0, y = 0, relative = 0;
  SDL_Event e;
  while (SDL_WaitEvent(&e)) {
    switch (e.type) {
      case SDL_WINDOWEVENT:
        if (e.window.event != SDL_WINDOWEVENT_FOCUS_GAINED || relative) break;
        relative = 1;
        printf("relative mode: %s\n", SDL_SetRelativeMouseMode(SDL_TRUE) ? SDL_GetError() : "on");
        break;
      case SDL_MOUSEMOTION:
        x += e.motion.xrel;
        y += e.motion.yrel;
        break;
      case SDL_MOUSEBUTTONDOWN: printf("the mouse went %d %d\n", x, y); x = y = 0; break;
      case SDL_CONTROLLERBUTTONDOWN: printf("%s down\n", SDL_GameControllerGetStringForButton(e.cbutton.button)); break;
      case SDL_CONTROLLERBUTTONUP: printf("%s up\n", SDL_GameControllerGetStringForButton(e.cbutton.button)); break;
      case SDL_CONTROLLERAXISMOTION: printf("%s %d\n", SDL_GameControllerGetStringForAxis(e.caxis.axis), e.caxis.value); break;
      case SDL_KEYUP: printf("%s up\n", SDL_GetKeyName(e.key.keysym.sym)); break;
      case SDL_KEYDOWN:
        if (e.key.keysym.sym == SDLK_ESCAPE) *nowhere = 1;
        if (e.key.keysym.sym == SDLK_F1) timed();
        printf("%s down\n", SDL_GetKeyName(e.key.keysym.sym));
    }
    fflush(stdout);
  }
  return 1;
}
