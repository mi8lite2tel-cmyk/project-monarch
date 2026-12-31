// Libraries that a game needs and that neither it nor the app has. Valve asks games to bring
// what the Steam runtime does not have, and not all do. They come from Ubuntu's own server,
// from a list with their SHA-256 that is part of the app (steam/libraries.py).
#pragma once
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "install.h"

namespace monarch_steam {

struct LibraryPlaces {
  std::string list;               // the text of steam/libraries.txt
  std::vector<std::string> have;  // folders with the libraries of the app
  std::string to;                 // folder for those that are loaded
  std::string root;               // "/" of the programs that Tools::run starts, a folder below its /tmp is used
};

struct LibraryReport {
  std::vector<std::string> loaded;
  std::vector<std::string> unknown;  // needed, but neither here nor in the list
};

// Loads what programs[0] needs, directly or through other libraries. The rest of `programs` are
// the other files of the game: what only those lack is loaded if the name is in `wanted`, the
// names a game looked for in vain while it ran. A name that nothing needs is a question of the
// game, whether a system has this library, and stays as it is. Tools::progress gets 0 to 1.
LibraryReport loadLibraries(const std::vector<std::string>& programs, const std::set<std::string>& wanted, const LibraryPlaces&, const Tools&);

}  // namespace monarch_steam
