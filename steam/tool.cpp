#include "tool.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

#include "archive.h"
#include "install.h"

namespace monarch_steam {

namespace {

constexpr const char* kGames[] = {"552100"};  // Brick Rigs

// One word of the client's text format: a brace or what stands in quotes. False at the end.
struct Word { std::string text; size_t begin, end; bool quoted; };
bool next(const std::string& s, size_t& at, Word& w) {
  at = s.find_first_of("\"{}", at);
  if (at == s.npos) return false;
  w = {"", at, at + 1, s[at] == '"'};
  if (w.quoted) {
    while (w.end < s.size() && s[w.end] != '"') {
      if (s[w.end] == '\\') w.end++;
      if (w.end < s.size()) w.text += s[w.end++];
    }
    if (w.end >= s.size()) return false;
    w.end++;
  } else w.text = s[at];
  at = w.end;
  return true;
}

// The place after the opening brace of `name` among the entries that start at `at`, or npos.
size_t inside(const std::string& s, size_t at, const std::string& name) {
  Word key, value;
  while (next(s, at, key) && key.quoted && next(s, at, value)) {
    if (value.quoted) continue;
    if (value.text != "{") return s.npos;
    if (key.text == name) return at;
    for (int depth = 1; depth;) {
      if (!next(s, at, value)) return s.npos;
      if (!value.quoted) depth += value.text == "{" ? 1 : -1;
    }
  }
  return s.npos;
}

}  // namespace

bool chooseMonarch(std::string& config, const std::string& app) {
  size_t at = 0;
  for (const char* name : {"InstallConfigStore", "Software", "Valve", "Steam"}) if ((at = inside(config, at, name)) == config.npos) return false;
  const std::string entry = "\n\"" + app + "\"\n{\n\"name\"\t\"monarch\"\n\"config\"\t\"\"\n\"priority\"\t\"250\"\n}\n";
  const size_t mapping = inside(config, at, "CompatToolMapping");
  if (mapping == config.npos) config.insert(at, "\n\"CompatToolMapping\"\n{" + entry + "}\n");
  else if (inside(config, mapping, app) == config.npos) config.insert(mapping, entry);
  else return false;
  return true;
}

void offerMonarch(const std::string& root) {
  const std::string client = root + kClient, tool = client + "/compatibilitytools.d/monarch";
  makeFolders(tool + "/");
  writeFile(tool + "/compatibilitytool.vdf", R"("compatibilitytools"
{
  "compat_tools"
  {
    "monarch"
    {
      "install_path" "."
      "display_name" "Monarch"
      "from_oslist" "linux"
      "to_oslist" "linux"
    }
  }
}
)");
  writeFile(tool + "/toolmanifest.vdf", R"("manifest"
{
  "version" "2"
  "commandline" "/run %verb%"
}
)");
  // monarch-host gives programs for x86-64 to the app (host/games.h), so there is nothing else to do.
  writeFile(tool + "/run", "#!/bin/sh\nshift\nexec \"$@\"\n");
  chmod((tool + "/run").c_str(), 0700);

  const std::string file = client + "/config/config.vdf";
  std::ifstream in(file, std::ios::binary);
  if (!in) return;  // nobody has signed in yet
  std::string config{std::istreambuf_iterator<char>(in), {}};
  bool changed = false;
  for (const char* app : kGames) changed |= chooseMonarch(config, app);
  if (!changed) return;
  writeFile(file + ".new", config);
  chmod((file + ".new").c_str(), 0600);
  if (rename((file + ".new").c_str(), file.c_str())) throw std::runtime_error("cannot change the settings of Steam");
}

}  // namespace monarch_steam
