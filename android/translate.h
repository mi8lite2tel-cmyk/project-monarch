#pragma once
#include <string>
#include <vector>

// Translates the game for this phone when the app starts.
namespace monarch_app {

// Translates the programs and all their libraries and returns when they are ready, which can
// take minutes. If Android ends the app before that, the next call goes on from there. That is
// a quick draft. After the player has been in the game, the next call translates the functions
// again that the game spent its time in, which takes seconds.
void translate(const std::vector<std::string>& programs, const std::string& game);

}  // namespace monarch_app
