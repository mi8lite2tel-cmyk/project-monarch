// How Monarch gets into the settings of the Steam client. Usage: tool <folder>
#include "../../steam/tool.h"

#include <cstdio>
#include <fstream>
#include <iterator>

#include "../../steam/archive.h"

int g_failed = 0;

void expect(const char* what, std::string config, const char* wanted) {
  const bool changed = monarch_steam::chooseMonarch(config, "552100");
  std::string tight;
  for (char c : config) if (!isspace(static_cast<unsigned char>(c))) tight += c;
  if (tight == wanted && changed == (tight.find("monarch") != tight.npos)) return;
  printf("%s: %s\n", what, config.c_str());
  g_failed = 1;
}

int main(int argc, char** argv) {
  if (argc != 2) return 2;
#define ALL(steam) R"("InstallConfigStore"{"Software"{"Valve"{"Steam"{)" steam "}}}}"
#define ENTRY R"("552100"{"name""monarch""config""""priority""250"})"
  expect("no choice yet", "\"InstallConfigStore\"\n{\n\"Software\"\n{\n\"Valve\"\n{\n\"Steam\"\n{\n\"a\"\t\"}\"\n}\n}\n}\n}\n", ALL(R"("CompatToolMapping"{)" ENTRY R"(}"a""}")"));
  expect("a choice for another game", ALL(R"("x"{"CompatToolMapping"{}}"CompatToolMapping"{"0"{"name""p"}})"), ALL(R"("x"{"CompatToolMapping"{}}"CompatToolMapping"{)" ENTRY R"("0"{"name""p"}})"));
  expect("the player's own choice", ALL(R"("q""a\"{""CompatToolMapping"{"0"{}"552100"{"name""p"}})"), ALL(R"("q""a\"{""CompatToolMapping"{"0"{}"552100"{"name""p"}})"));
  for (const char* odd : {"", "\"", "\"InstallConfigStore\"{\"Software\"{", "{}", "\"InstallConfigStore\"\"x\""}) expect("a damaged file", odd, odd);

  // Twice: the second start finds everything there.
  const std::string root = argv[1], file = root + "/home/steam/client/config/config.vdf";
  monarch_steam::offerMonarch(root);
  monarch_steam::makeFolders(file);
  monarch_steam::writeFile(file, ALL(""));
  std::string text;
  for (int i = 0; i < 2; i++) {
    monarch_steam::offerMonarch(root);
    std::ifstream in(file);
    text.assign(std::istreambuf_iterator<char>(in), {});
    if (text.find("monarch") == text.npos || text.find("monarch") != text.rfind("monarch")) printf("the settings are %s\n", text.c_str()), g_failed = 1;
  }
  return g_failed;
}
