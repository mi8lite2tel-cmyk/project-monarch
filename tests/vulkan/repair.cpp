// repair <abilities, like 110> <shader> <output>: changes a shader as the bridge does.
// repair link <vertex shader> <pixel shader> <output>: gives the vertex shader what the other reads.
// repair geometry <location of the layer or -> <geometry shader> <output>: writes it as glslang would.
// repair layer <location> <pixel shader> <output>: it gets the layer from there.
// repair empty <kind> <output>: a shader that does nothing.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../bridge/vulkan/shaders.h"

static std::vector<uint32_t> load(const char* name) {
  std::vector<uint32_t> code(1 << 20);
  FILE* f = fopen(name, "rb");
  code.resize(f ? fread(code.data(), 4, code.size(), f) : 0);
  if (f) fclose(f);
  return code;
}
static int save(const char* name, const std::vector<uint32_t>& code) {
  FILE* f = fopen(name, "wb");
  return code.empty() || !f || fwrite(code.data(), 4, code.size(), f) != code.size() || fclose(f);
}

int main(int argc, char** argv) {
  if (argc == 5 && !strcmp(argv[1], "link")) {
    const auto pixel = load(argv[3]), before = load(argv[2]);
    for (size_t n = 0; n < before.size(); n++) monarch_vulkan::withOutputsFor(pixel, {before.begin(), before.begin() + long(n)});
    return save(argv[4], monarch_vulkan::withOutputsFor(pixel, before));
  }
  if (argc == 5 && !strcmp(argv[1], "geometry")) {
    const auto code = load(argv[3]);
    const uint32_t layerAt = strcmp(argv[2], "-") ? uint32_t(atoi(argv[2])) : ~0u;
    for (size_t n = 0; n < code.size(); n++) monarch_vulkan::plainGeometry({code.begin(), code.begin() + long(n)}, layerAt);
    return save(argv[4], monarch_vulkan::plainGeometry(code, layerAt));
  }
  if (argc == 5 && !strcmp(argv[1], "layer")) return save(argv[4], monarch_vulkan::withLayerFrom(uint32_t(atoi(argv[2])), load(argv[3])));
  if (argc == 4 && !strcmp(argv[1], "empty")) return save(argv[3], monarch_vulkan::emptyShader(uint32_t(atoi(argv[2]))));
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
