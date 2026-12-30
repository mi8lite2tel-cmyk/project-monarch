// Valve's Steam client inside the app: brings its files (steam/install.h) and runs it with monarch-host (host/).
#pragma once
#include <jni.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace monarch_app {

// Ends what an earlier run left behind, loads the client if it is missing or old, and describes the
// phone to it. `files` is the folder of the app. Shows how far it is.
void prepareSteam(JavaVM*, const std::string& files, std::vector<std::string> nameServers);
// Starts the client; its windows go to the X server, which has to run already.
void startSteam();
int waitForSteam();  // until the player closes it; its exit code
void stopSteam();    // with everything that it started

}  // namespace monarch_app
