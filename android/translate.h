#pragma once
#include <string>
#include <vector>

struct ANativeActivity;
struct ALooper;

// Translates the game for this phone when the app starts for the first time.
namespace monarch_app {

// On the main thread, before anything else: windows with the progress will belong to this activity.
void attach(ANativeActivity*, ALooper*);

// Translates the programs and all their libraries and returns when they are ready, which can
// take many minutes. If Android ends the app before that, the next call goes on from there.
void translate(const std::vector<std::string>& programs, const std::string& game);

}  // namespace monarch_app
