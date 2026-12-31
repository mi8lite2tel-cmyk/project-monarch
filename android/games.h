// A game that the player starts in Steam. monarch-host stands for it among the programs of the client
// (host/games.h) and waits. The game itself runs in another process of the app, in a window of its own:
// Steam goes on beside it, and the memory of the game is free again when it ends.
#pragma once
#include <string>
#include <vector>

struct ANativeActivity;
struct ALooper;

namespace monarch_app {

struct Game {
  std::string folder, program;  // as the client sees them
  std::vector<std::string> arguments, environment;
};

// The process of Steam, on its main thread: opens the window of a game that Steam starts. What follows is
// called in a thread of its own: `started`, then `ended` after the end. Between the two, `again` says whether the
// game shall start once more, without a word to Steam, because it ended by itself and the next try has better prospects.
struct GameEvents {
  void (*started)() = nullptr;
  bool (*again)(int code) = nullptr;
  void (*ended)() = nullptr;
};
void attachGames(ANativeActivity*, ALooper*, GameEvents);
// From now on games may come. `root` is the folder of the client.
void acceptGames(const std::string& root);

// Whether this process is the one for a game.
bool isGameProcess();
// Tells the process of Steam that the window is open. It waits only half a minute for that.
void meetSteam(const std::string& root);
// Which game to run. Throws if no game waits. `steamEndsIt` is called when Steam wants the game to end.
Game takeGame(void (*steamEndsIt)());
void tellGameEnded(int code);

// The programs for x86-64 in the folder of the game, and the library of the client that games open.
std::vector<std::string> programsOf(const Game&, const std::string& root);
// The variables that the game gets: those of Steam without what is meant for programs for ARM64.
std::vector<std::string> environmentOf(const Game&);

}  // namespace monarch_app
