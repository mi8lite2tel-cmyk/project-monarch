/* Prints what a game gets from SDL: the mouse as a 3D game reads it for its camera
   (relative mode) and the gamepad. Ends with the Escape key. */
#include <SDL.h>
#include <stdio.h>

int main(void) {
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
      case SDL_KEYDOWN: if (e.key.keysym.sym == SDLK_ESCAPE) return printf("end\n"), 0;
    }
    fflush(stdout);
  }
  return 1;
}
