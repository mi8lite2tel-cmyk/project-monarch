// The window that tells how far something is that takes minutes.
#pragma once
#include <string>

struct ANativeActivity;
struct ALooper;

namespace monarch_app {

// On the main thread, before anything else: the windows will belong to this activity.
void attachProgress(ANativeActivity*, ALooper*);

// The rest is for any thread.
void beginProgress(const std::string& title);
// `done` goes from 0 to 1, less than 0: not known yet. The window adds how long the rest will take.
void tellProgress(const std::string& text, double done);
// Closes the window. With a text, another one with it and this button stays until the player closes it.
void endProgress(const std::string& title = {}, const std::string& text = {}, const std::string& button = {});

std::string minutes(double seconds);

}  // namespace monarch_app
