// Monarch as a "compatibility tool", the way that Steam has for programs which start games
// (docs/steam-compat-tool-interface.md of Valve's steam-runtime-tools). Without it the client for
// ARM64 would start games for x86-64 with Valve's emulator, in a container that Android does not allow.
#pragma once
#include <string>

namespace monarch_steam {

// Puts the tool into the folder of the client and chooses it for the games that Monarch is meant
// for, unless the player has chosen something else. Only while the client does not run.
void offerMonarch(const std::string& root);

// Adds the choice to the text of the client's config/config.vdf. False: nothing to do.
bool chooseMonarch(std::string& config, const std::string& app);

}  // namespace monarch_steam
