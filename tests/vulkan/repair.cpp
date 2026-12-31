// repair <abilities, like 110> <shader> <output>: changes a shader as the bridge does.
#include <cstdio>

#include "../../bridge/vulkan/shaders.h"

int main(int argc, char** argv) {
  std::vector<uint32_t> code(1 << 16);
  FILE* in = argc == 4 ? fopen(argv[2], "rb") : nullptr, *out = in ? fopen(argv[3], "wb") : nullptr;
  if (!out) return 1;
  code.resize(fread(code.data(), 4, code.size(), in));
  auto repaired = monarch_vulkan::repairShader(code.data(), code.size(), {argv[1][0] == '1', argv[1][1] == '1', argv[1][2] == '1'});
  if (repaired.empty()) return printf("unchanged\n"), 2;
  // Cut off anywhere it must not read past the end.
  for (size_t n = 0; n < code.size(); n++) monarch_vulkan::repairShader(std::vector<uint32_t>(code.begin(), code.begin() + long(n)).data(), n, {true, true, false});
  return fwrite(repaired.data(), 4, repaired.size(), out) != repaired.size();
}
