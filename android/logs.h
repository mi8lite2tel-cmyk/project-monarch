// The logs of the app. Each process writes one, where a PC can fetch it: adb pull <logs>/log.txt.
// If the app knows a server (`logs` among its assets, see build.sh), the log of a game that breaks off
// or has errors goes there by itself, after the player has said yes once. Without a server, and if the player
// wants, another app of the phone passes it on.
#pragma once

struct ANativeActivity;
struct ALooper;
#include <string>

namespace monarch_app {

// Lines of a log that tell whether the run ended as it should.
inline constexpr char kEnded[] = "monarch: the game ended with code ", kHidden[] = "monarch: not visible\n", kVisible[] = "monarch: visible\n", kFailed[] = "monarch: cannot go on: ";

const char* build();  // number and commit of the app

// Main thread, at the start of the process: from now on everything that it prints goes to `folder`/log.txt.
// The process of a game writes to the folder `game` in the one of the process of Steam, which sends both.
void beginLog(ANativeActivity*, ALooper*, const std::string& folder, bool isGame);
// Whether logs go to a server.
bool sendsLogs();
// Main thread, without a server: asks for an app that passes on the log of the last run, if that broke off.
bool shareBrokenLog();
// The key Log: the player decides what happens with the log. Main thread.
void offerLog();

// For any thread but the main one, they take their time. Nothing happens if all went well or no server is known.
void watchGameLog();  // a game starts; does not take time. If it has errors, its log is sent while it runs.
bool gameBroke();    // the last one could not go on, failed or broke off while it was visible
void sendGameLog();  // the process of the game has ended
void sendOwnLog();   // this process cannot go on

}  // namespace monarch_app
