/* Two windows, one over the other: prints which one the player has in front. */
#include <SDL.h>
#include <stdio.h>

int main(void) {
  if (SDL_Init(SDL_INIT_VIDEO)) return printf("SDL: %s\n", SDL_GetError()), 1;
  SDL_Window* windows[2];
  for (int i = 0; i < 2; i++) {
    windows[i] = SDL_CreateWindow(i ? "second" : "first", 0, 0, 640, 360, SDL_WINDOW_SHOWN);
    if (!windows[i]) return printf("window: %s\n", SDL_GetError()), 1;
    SDL_FillRect(SDL_GetWindowSurface(windows[i]), NULL, i ? 0x800000 : 0x008000);
    SDL_UpdateWindowSurface(windows[i]);
  }
  for (SDL_Event e; SDL_WaitEvent(&e);) {
    if (e.type == SDL_KEYDOWN) return 0;
    if (e.type == SDL_MOUSEBUTTONDOWN) printf("a click in the %s window\n", SDL_GetWindowTitle(SDL_GetWindowFromID(e.button.windowID))), fflush(stdout);
  }
  return 1;
}
