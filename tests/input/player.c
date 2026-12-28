/* Prints what a game gets from SDL: the mouse as a 3D game reads it for its camera
   (relative mode) and the gamepad. Like many games it wants to know about its own crashes,
   which must not get in the way of the app around it. The Escape key makes one. */
#include <SDL.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile sig_atomic_t told;
static volatile int* volatile nowhere;
static int deep(int n) { volatile int a[8]; a[n % 8] = n; return n ? deep(n - 1) + a[n % 8] : 0; }
static void crashed(int n) { printf("crashed with signal %d, sum %d\n", n, deep(500)); fflush(stdout); _exit(3); }
static void tell(int n) { told = n; }

int main(void) {
  signal(SIGSEGV, crashed);
  signal(SIGUSR2, tell);
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, NULL);
  kill(getpid(), SIGUSR2);  /* to the process: any of its threads may get it */
  for (int i = 0; i < 1000 && !told; i++) usleep(1000);
  printf("told by signal %d\n", (int)told);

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
      case SDL_KEYDOWN: if (e.key.keysym.sym == SDLK_ESCAPE) *nowhere = 1;
    }
    fflush(stdout);
  }
  return 1;
}
