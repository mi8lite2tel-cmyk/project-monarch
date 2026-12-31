// The drivers of PCs forgive what others may not. Four things that the shaders of
// Unreal Engine 4 do:
//
// - RWTexture2D<float4> says that the image behind it holds 32-bit numbers. Games put
//   images of any format there, and the same with buffers of vertices that are read as
//   Buffer<float4>. Then the result is not defined. Without a declared format it is:
//   for reading always, for writing if the driver offers that.
// - Notes for tools (SPV_GOOGLE_*) that need extensions of Vulkan. They mean nothing
//   to a driver.
// - A vertex shader chooses the layer without the extension for it. Where the driver
//   does not have it, everything lands in the first layer, but the game goes on.
// - A pixel shader reads what the vertex shader before it does not write. Drivers for
//   Adreno then refuse the whole pipeline with VK_ERROR_UNKNOWN.
#include "shaders.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>

namespace monarch_vulkan {
namespace {

// Numbers from the SPIR-V specification.
enum Op : uint32_t {
  kUndef = 1, kName = 5, kExtension = 10, kCapability = 17, kTypeImage = 25, kTypeArray = 28, kTypeRuntimeArray = 29, kTypeStruct = 30, kTypePointer = 32, kTypeFunction = 33,
  kFunctionParameter = 55, kFunctionCall = 57, kVariable = 59, kImageTexelPointer = 60, kLoad = 61, kDecorate = 71, kCopyObject = 83, kImageRead = 98, kSelect = 169, kPhi = 245,
  kImageSparseRead = 320, kDecorateString = 5632, kMemberDecorateString = 5633
};
constexpr uint32_t kWriteAny = 56, kReadAny = 55, kLayerFromVertex = 5254;                 // capabilities
constexpr uint32_t kLocation = 30, kBuiltIn = 11, kLayer = 9, kCounterBuffer = 5634;       // decorations

struct Instruction {
  uint32_t op, count;       // count of the operands
  const uint32_t* operand;
};

template <class F> bool each(const uint32_t* code, size_t words, F f) {
  for (size_t i = 5; i < words;) {
    const uint32_t length = code[i] >> 16;
    if (!length || length > words - i) return false;
    f(Instruction{code[i] & 0xffff, length - 1, code + i + 1});
    i += length;
  }
  return true;
}

std::string_view text(const Instruction& i) {
  auto* s = reinterpret_cast<const char*>(i.operand);
  return {s, strnlen(s, i.count * 4)};
}

// Instructions that yield an image, their type comes first.
bool yieldsImage(uint32_t op) { return op == kUndef || op == kFunctionParameter || op == kFunctionCall || op == kLoad || op == kCopyObject || op == kSelect || op == kPhi; }

struct Formats {
  std::set<uint32_t> open;                       // image types that lose their format
  std::unordered_map<uint32_t, uint32_t> same;  // types that are then a second copy of another
  bool write = false, read = false;             // of images that shaders write to
};

Formats formatsToOpen(const uint32_t* code, size_t words, const ShaderAbilities& can) {
  Formats r;
  std::vector<Instruction> types;
  std::unordered_map<uint32_t, uint32_t> pointee, typeOf;
  std::set<uint32_t> written, readTypes, fixed;
  bool unknown = false;
  each(code, words, [&](const Instruction& i) {
    auto* a = i.operand;
    if (i.op == kTypeImage && i.count >= 8) {
      types.push_back(i);
      if (a[6] == 1 && a[7]) r.open.insert(a[0]);
      if (a[6] == 2 && a[7]) written.insert(a[0]);
    } else if (i.op == kTypePointer) {
      pointee[a[0]] = a[2];
    } else if ((yieldsImage(i.op) || i.op == kVariable) && i.count >= 2) {
      typeOf[a[1]] = a[0];
    } else if ((i.op == kImageRead || i.op == kImageSparseRead) && i.count >= 3) {
      if (auto t = typeOf.find(a[2]); t != typeOf.end()) readTypes.insert(t->second);
      else unknown = true;
    } else if (i.op == kImageTexelPointer && i.count >= 3) {  // atomics need the format
      if (auto t = typeOf.find(a[2]); t != typeOf.end() && pointee.count(t->second)) fixed.insert(pointee[t->second]);
      else unknown = true;
    }
  });
  if (!can.writeAny || unknown) written.clear();
  for (uint32_t t : written) {
    const bool isRead = readTypes.count(t);
    if (fixed.count(t) || (isRead && !can.readAny)) continue;
    r.open.insert(t);
    r.write = true;
    r.read |= isRead;
  }
  if (r.open.empty()) return r;
  std::map<std::vector<uint32_t>, uint32_t> first;
  for (auto& t : types) {
    std::vector<uint32_t> what(t.operand + 1, t.operand + t.count);
    if (r.open.count(t.operand[0])) what[6] = 0;
    auto [at, isNew] = first.emplace(std::move(what), t.operand[0]);
    if (!isNew) r.same[t.operand[0]] = at->second;
  }
  return r;
}

}  // namespace

std::vector<uint32_t> repairShader(const uint32_t* code, size_t words, const ShaderAbilities& can) {
  if (words < 5 || code[0] != 0x07230203) return {};
  bool notes = false, layer = false, writesAny = false, readsAny = false;
  uint32_t locations = 0;
  const bool whole = each(code, words, [&](const Instruction& i) {
    if (i.op == kExtension) notes |= text(i).starts_with("SPV_GOOGLE_");
    if (i.op == kCapability) layer |= i.operand[0] == kLayerFromVertex, writesAny |= i.operand[0] == kWriteAny, readsAny |= i.operand[0] == kReadAny;
    if (i.op == kDecorate && i.count >= 3 && i.operand[1] == kLocation && i.operand[2] >= locations) locations = i.operand[2] + 1;
  });
  if (!whole) return {};
  layer &= !can.layer;
  const Formats formats = formatsToOpen(code, words, can);
  if (!notes && !layer && formats.open.empty()) return {};

  std::vector<uint32_t> out(code, code + 5);
  out.reserve(words + 4);
  auto capability = [&](uint32_t c) { out.push_back(2 << 16 | kCapability), out.push_back(c); };
  if (formats.write && !writesAny) capability(kWriteAny);
  if (formats.read && !readsAny) capability(kReadAny);
  auto one = [&](uint32_t& type) { if (auto s = formats.same.find(type); s != formats.same.end()) type = s->second; };
  each(code, words, [&](const Instruction& i) {
    auto* a = i.operand;
    if (notes) {
      if (i.op == kExtension && text(i).starts_with("SPV_GOOGLE_")) return;
      if (i.op == kDecorateString || i.op == kMemberDecorateString) return;
      if (i.op == 332 && i.count >= 2 && a[1] == kCounterBuffer) return;  // OpDecorateId
    }
    if (layer && ((i.op == kCapability && a[0] == kLayerFromVertex) || (i.op == kExtension && text(i) == "SPV_EXT_shader_viewport_index_layer"))) return;
    if ((i.op == kTypeImage || i.op == kName || i.op == kDecorate) && formats.same.count(a[0])) return;
    const size_t start = out.size() + 1;
    out.insert(out.end(), a - 1, a + i.count);
    uint32_t* o = &out[start];
    if (layer && i.op == kDecorate && i.count >= 3 && a[1] == kBuiltIn && a[2] == kLayer) o[1] = kLocation, o[2] = locations;
    if (formats.open.empty()) return;
    if (i.op == kTypeImage && formats.open.count(a[0])) o[7] = 0;
    else if (i.op == kTypePointer) one(o[2]);
    else if (i.op == kTypeArray || i.op == kTypeRuntimeArray) one(o[1]);
    else if (i.op == kTypeStruct || i.op == kTypeFunction) for (uint32_t k = 1; k < i.count; k++) one(o[k]);
    else if (yieldsImage(i.op)) one(o[0]);
  });
  return out;
}

namespace {

enum : uint32_t {
  kSource = 3, kSourceContinued = 2, kSourceExtension = 4, kMemberName = 6, kLine = 8, kMemoryModel = 14, kEntryPoint = 15, kExecutionMode = 16, kTypeVoid = 19, kTypeInt = 21, kTypeFloat = 22, kTypeVector = 23,
  kConstant = 43, kConstantNull = 46, kFunction = 54, kFunctionEnd = 56, kStore = 62, kMemberDecorate = 72, kLabel = 248, kReturn = 253, kNoLine = 317, kModuleProcessed = 330
};
constexpr uint32_t kInput = 1, kOutput = 3, kComponent = 31;

struct Place {  // what one location holds, from `component` on
  uint32_t component, count;
  uint32_t kind, isSigned;  // kTypeInt or kTypeFloat, 32 bits
};

// The inputs or outputs of a shader by their locations. Those of other sizes than 32 bits are left out.
std::multimap<uint32_t, Place> places(const std::vector<uint32_t>& code, uint32_t storage) {
  struct Type { uint32_t op, a = 0, b = 0; std::vector<uint32_t> members; };
  std::unordered_map<uint32_t, Type> types;
  std::unordered_map<uint32_t, uint32_t> constants, locations, components;
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> memberLocations;
  std::vector<std::pair<uint32_t, uint32_t>> variables;  // pointer type, id
  each(code.data(), code.size(), [&](const Instruction& i) {
    auto* a = i.operand;
    if (i.op == kDecorate && i.count >= 3 && a[1] == kLocation) locations[a[0]] = a[2];
    else if (i.op == kDecorate && i.count >= 3 && a[1] == kComponent) components[a[0]] = a[2];
    else if (i.op == kMemberDecorate && i.count >= 4 && a[2] == kLocation) memberLocations[{a[0], a[1]}] = a[3];
    else if (i.op == kTypeStruct && i.count) types[a[0]] = {i.op, 0, 0, {a + 1, a + i.count}};
    else if ((i.op == kTypeInt || i.op == kTypeVector || i.op == kTypeArray || i.op == kTypePointer) && i.count >= 3) types[a[0]] = {i.op, a[1], a[2], {}};
    else if (i.op == kTypeFloat && i.count >= 2) types[a[0]] = {i.op, a[1], 0, {}};
    else if (i.op == kConstant && i.count >= 3) constants[a[1]] = a[2];
    else if (i.op == kVariable && i.count >= 3 && a[2] == storage) variables.emplace_back(a[0], a[1]);
  });
  std::multimap<uint32_t, Place> all;
  auto put = [&](auto& self, uint32_t type, uint32_t location, uint32_t component, int depth) -> uint32_t {  // how many locations it takes
    const auto at = types.find(type);
    if (at == types.end() || depth > 4) return 1;
    const Type& t = at->second;
    if (t.op == kTypeArray) {
      const uint32_t n = constants.count(t.b) ? std::min(constants[t.b], 64u) : 0;
      uint32_t next = location;
      for (uint32_t k = 0; k < n; k++) next += self(self, t.a, next, component, depth + 1);
      return next - location;
    }
    if (t.op == kTypeStruct) {
      for (uint32_t m = 0; m < t.members.size(); m++) if (auto l = memberLocations.find({type, m}); l != memberLocations.end()) self(self, t.members[m], l->second, 0, depth + 1);
      return 0;
    }
    const auto element = t.op == kTypeVector ? types.find(t.a) : at;
    if (element != types.end() && (element->second.op == kTypeInt || element->second.op == kTypeFloat) && element->second.a == 32)
      all.emplace(location, Place{component, t.op == kTypeVector ? t.b : 1, element->second.op, element->second.b});
    return 1;
  };
  for (auto& [pointer, id] : variables)
    if (auto p = types.find(pointer); p != types.end() && p->second.op == kTypePointer) {
      const auto l = locations.find(id);
      const bool isBlock = types.count(p->second.b) && types[p->second.b].op == kTypeStruct;
      if (l != locations.end() || isBlock) put(put, p->second.b, l != locations.end() ? l->second : 0, components.count(id) ? components[id] : 0, 0);
    }
  return all;
}

}  // namespace

std::vector<uint32_t> withOutputsFor(const std::vector<uint32_t>& pixel, const std::vector<uint32_t>& before) {
  std::vector<std::pair<uint32_t, Place>> missing;
  const auto written = places(before, kOutput);
  for (auto& input : places(pixel, kInput)) if (!written.count(input.first)) missing.push_back(input);
  if (missing.empty()) return {};

  // Types of numbers may stand in a shader only once.
  std::map<std::vector<uint32_t>, uint32_t> types;
  uint32_t entry = 0;
  bool whole = each(before.data(), before.size(), [&](const Instruction& i) {
    if ((i.op == kTypeInt || i.op == kTypeFloat || i.op == kTypeVector || i.op == kTypePointer) && i.count >= 2) {
      std::vector<uint32_t> what(i.operand, i.operand + i.count);
      what[0] = i.op;
      types.emplace(std::move(what), i.operand[0]);
    }
    if (i.op == kEntryPoint && i.count >= 2 && !entry) entry = i.operand[1];
  });
  if (!whole || !entry) return {};
  uint32_t bound = before[3];
  std::vector<uint32_t> notes, declarations, stores, variables;
  auto add = [](std::vector<uint32_t>& to, uint32_t op, std::initializer_list<uint32_t> operands) {
    to.push_back(uint32_t(operands.size() + 1) << 16 | op);
    to.insert(to.end(), operands);
  };
  auto type = [&](std::vector<uint32_t> what) {
    auto [at, isNew] = types.emplace(what, bound);
    if (isNew) {
      declarations.push_back(uint32_t(what.size() + 1) << 16 | what[0]);
      declarations.push_back(bound++);
      declarations.insert(declarations.end(), what.begin() + 1, what.end());
    }
    return at->second;
  };
  for (auto& [location, p] : missing) {
    uint32_t t = p.kind == kTypeInt ? type({kTypeInt, 32, p.isSigned}) : type({kTypeFloat, 32});
    if (p.count > 1) t = type({kTypeVector, t, p.count});
    const uint32_t pointer = type({kTypePointer, kOutput, t}), zero = bound++, variable = bound++;
    add(declarations, kConstantNull, {t, zero});
    add(declarations, kVariable, {pointer, variable, kOutput});
    add(notes, kDecorate, {variable, kLocation, location});
    if (p.component) add(notes, kDecorate, {variable, kComponent, p.component});
    add(stores, kStore, {variable, zero});
    variables.push_back(variable);
  }

  std::vector<uint32_t> out(before.begin(), before.begin() + 5);
  out[3] = bound;
  bool noted = false, declared = false, inside = false, stored = false;
  each(before.data(), before.size(), [&](const Instruction& i) {
    if (!noted && i.op >= kTypeVoid && i.op <= kFunction) out.insert(out.end(), notes.begin(), notes.end()), noted = true;
    if (!declared && i.op == kFunction) out.insert(out.end(), declarations.begin(), declarations.end()), declared = true;
    if (inside && !stored && i.op != kLabel && i.op != kVariable && i.op != kLine && i.op != kNoLine && i.op != kFunctionParameter) out.insert(out.end(), stores.begin(), stores.end()), stored = true;
    if (i.op == kFunction && i.count >= 2 && i.operand[1] == entry) inside = true;
    const size_t start = out.size();
    out.insert(out.end(), i.operand - 1, i.operand + i.count);
    if (i.op == kEntryPoint && i.operand[1] == entry) {
      out.insert(out.end(), variables.begin(), variables.end());
      out[start] += uint32_t(variables.size()) << 16;
    }
  });
  return stored ? out : std::vector<uint32_t>{};
}

std::vector<uint32_t> without(uint32_t parts, const std::vector<uint32_t>& code) {
  if (code.size() < 5) return code;
  std::vector<uint32_t> out(code.begin(), code.begin() + 5);
  each(code.data(), code.size(), [&](const Instruction& i) {
    if ((parts & kNames) && (i.op == kName || i.op == kMemberName || (i.op >= kSourceContinued && i.op <= kSourceExtension) || i.op == kLine || i.op == kNoLine || i.op == kModuleProcessed)) return;
    if (i.op == kDecorate && i.count == 2) {
      const uint32_t what = i.operand[1];
      if ((parts & kPrecision) && what == 0) return;                   // RelaxedPrecision
      if ((parts & kStraight) && what == 13) return;
      if ((parts & kExactness) && (what == 18 || what == 42)) return;  // Invariant, NoContraction
    }
    if ((parts & kPrecision) && i.op == kMemberDecorate && i.count == 3 && i.operand[2] == 0) return;
    if ((parts & kExactness) && i.op == kExecutionMode && i.count >= 2 && i.operand[1] == 9) return;  // EarlyFragmentTests
    out.insert(out.end(), i.operand - 1, i.operand + i.count);
  });
  return out;
}

std::vector<uint32_t> emptyShader(uint32_t model) {
  std::vector<uint32_t> code{0x07230203, 0x10000, 0, 5, 0};
  auto add = [&](uint32_t op, std::initializer_list<uint32_t> operands) {
    code.push_back(uint32_t(operands.size() + 1) << 16 | op);
    code.insert(code.end(), operands);
  };
  add(kCapability, {1});  // Shader
  add(kMemoryModel, {0, 1});
  add(kEntryPoint, {model, 3, 0x6e69616d, 0});  // "main"
  if (model == 4) add(kExecutionMode, {3, 7});  // OriginUpperLeft
  if (model == 5) add(kExecutionMode, {3, 17, 1, 1, 1});
  add(kTypeVoid, {1});
  add(kTypeFunction, {2, 1});
  add(kFunction, {1, 3, 0, 2});
  add(kLabel, {4});
  add(kReturn, {});
  add(kFunctionEnd, {});
  return code;
}

uint32_t freeLocation(const std::vector<uint32_t>& code) {
  uint32_t next = 0;
  each(code.data(), code.size(), [&](const Instruction& i) { if (i.op == kDecorate && i.count >= 3 && i.operand[1] == kLocation) next = std::max(next, i.operand[2] + 1); });
  return next;
}

std::vector<uint32_t> withLayerFrom(uint32_t location, const std::vector<uint32_t>& pixel) {
  if (pixel.size() < 5) return {};
  std::vector<uint32_t> out(pixel.begin(), pixel.begin() + 5);
  bool found = false;
  each(pixel.data(), pixel.size(), [&](const Instruction& i) {
    if (i.op == kCapability && i.operand[0] == 2) return;  // Geometry: only for the layer
    const size_t start = out.size() + 1;
    out.insert(out.end(), i.operand - 1, i.operand + i.count);
    if (i.op == kDecorate && i.count >= 3 && i.operand[1] == kBuiltIn && i.operand[2] == kLayer) out[start + 1] = kLocation, out[start + 2] = location, found = true;
  });
  return found ? out : std::vector<uint32_t>{};
}

std::vector<uint32_t> plainGeometry(const std::vector<uint32_t>& code, uint32_t layerAt) {
  enum : uint32_t { kPosition = 0, kExtract = 81, kConstruct = 80, kBitcast = 124, kLoad = 61, kAccessChain = 65, kEmit = 218, kEndPrimitive = 219, kGeometry = 3, kBlock = 2, kFlat = 14 };
  struct Input { uint32_t array, element, count; };  // types
  std::unordered_map<uint32_t, std::vector<uint32_t>> types;
  std::unordered_map<uint32_t, uint32_t> constants, builtIn;
  std::unordered_map<uint32_t, Input> inputs, loaded;  // by variable; by the value of the whole array
  std::unordered_map<uint32_t, uint32_t> variableOf;
  uint32_t vec4 = 0, uint = 0, sint = 0, position = 0, positionOut = 0, layer = 0, entry = 0, corners = 0;
  bool plain = code.size() > 5, inside = false;
  plain &= each(code.data(), code.size(), [&](const Instruction& i) {
    auto* a = i.operand;
    if (i.op == kEntryPoint && i.count >= 2) entry = a[1], plain &= a[0] == kGeometry;
    else if (i.op == kDecorate && i.count >= 3 && a[1] == kBuiltIn) builtIn[a[0]] = a[2];
    else if (i.op == kMemberDecorate && i.count >= 3 && a[2] == kBuiltIn) plain = false;  // has its blocks
    else if (i.op >= kTypeVoid && i.op <= 39 && i.count) {
      std::vector<uint32_t> what(a + 1, a + i.count);
      if (i.op == kTypeInt && i.count >= 3 && a[1] == 32) (a[2] ? sint : uint) = a[0];
      if (i.op == kTypeVector && i.count >= 3 && a[2] == 4 && types[a[1]] == std::vector<uint32_t>{kTypeFloat, 32}) vec4 = a[0];
      what.insert(what.begin(), i.op);
      types[a[0]] = std::move(what);
    } else if (i.op == kConstant && i.count >= 3) constants[a[1]] = a[2];
    else if (i.op == kVariable && i.count >= 3) {
      const auto& pointer = types[a[0]];
      const uint32_t type = pointer.size() == 3 ? pointer[2] : 0;
      if (a[2] == kInput) {
        const auto& t = types[type];
        const uint32_t count = t.size() == 3 && t[0] == kTypeArray && constants.count(t[2]) ? constants[t[2]] : 0;
        if (!count || count > 6) return void(plain = false);
        inputs[a[1]] = {type, t[1], count};
        corners = count;
        if (const auto b = builtIn.find(a[1]); b != builtIn.end()) plain &= b->second == kPosition, position = a[1];
      } else if (a[2] == kOutput) {
        if (const auto b = builtIn.find(a[1]); b != builtIn.end()) b->second == kPosition ? positionOut = a[1] : b->second == kLayer ? layer = a[1] : (plain = false, 0u);
      }
    } else if (i.op == kFunction) inside = true;
    else if (!inside) return;
    else if (i.op == kLoad && i.count >= 3) {
      if (const auto in = inputs.find(a[2]); in != inputs.end()) loaded[a[1]] = in->second, variableOf[a[1]] = a[2];
    } else if (i.op == kExtract && i.count >= 4 && loaded.count(a[2])) plain &= a[3] < loaded[a[2]].count;
    else if (i.op == kStore && i.count >= 2) plain &= !loaded.count(a[1]);
    else  // any other use of what gets another shape
      for (uint32_t k = 0; k < (i.op == kExtract ? 3 : i.count); k++) plain &= !loaded.count(a[k]) && !inputs.count(a[k]) && a[k] != positionOut && a[k] != layer;
  });
  if (!plain || !position || !positionOut || !vec4 || !entry || (layerAt != ~0u && !layer)) return {};

  uint32_t bound = code[3];
  std::vector<uint32_t> out(code.begin(), code.begin() + 5), declarations;
  auto add = [](std::vector<uint32_t>& to, uint32_t op, std::initializer_list<uint32_t> operands) {
    to.push_back(uint32_t(operands.size() + 1) << 16 | op);
    to.insert(to.end(), operands);
  };
  if (!uint) add(declarations, kTypeInt, {uint = bound++, 32, 0});
  if (!sint) add(declarations, kTypeInt, {sint = bound++, 32, 1});
  std::vector<uint32_t> numbers;
  for (uint32_t k = 0; k < corners; k++) add(declarations, kConstant, {sint, numbers.emplace_back(bound++), k});
  const uint32_t length = bound++, blockIn = bound++, blockOut = bound++, blocks = bound++, pointerIn = bound++, pointerOut = bound++;
  add(declarations, kConstant, {uint, length, corners});
  add(declarations, kTypeStruct, {blockIn, vec4});
  add(declarations, kTypeStruct, {blockOut, vec4});
  add(declarations, kTypeArray, {blocks, blockIn, length});
  add(declarations, kTypePointer, {pointerIn, kInput, blocks});
  add(declarations, kTypePointer, {pointerOut, kOutput, blockOut});
  // A type may stand there only once, except for pointers and structs.
  std::unordered_map<uint32_t, uint32_t> pointers;
  for (auto& [variable, in] : inputs) if (!pointers.count(in.element)) add(declarations, kTypePointer, {pointers[in.element] = bound++, kInput, in.element});
  const uint32_t vec4Out = bound++, sintOut = bound++, uintOut = bound++, handed = layerAt != ~0u ? bound++ : 0;
  add(declarations, kTypePointer, {vec4Out, kOutput, vec4});
  add(declarations, kTypePointer, {sintOut, kOutput, sint});
  add(declarations, kTypePointer, {uintOut, kOutput, uint});
  add(declarations, kVariable, {pointerIn, position, kInput});
  add(declarations, kVariable, {pointerOut, positionOut, kOutput});
  if (layer) add(declarations, kVariable, {sintOut, layer, kOutput});
  if (handed) add(declarations, kVariable, {uintOut, handed, kOutput});

  bool noted = false, declared = false;
  each(code.data(), code.size(), [&](const Instruction& i) {
    auto* a = i.operand;
    if (i.op == kName || i.op == kMemberName || i.op == kLine || i.op == kNoLine) return;
    if (!noted && i.op >= kTypeVoid && i.op <= kFunction && i.op != kDecorate) {
      noted = true;
      for (uint32_t block : {blockIn, blockOut}) add(out, kDecorate, {block, kBlock}), add(out, kMemberDecorate, {block, 0, kBuiltIn, kPosition});
      if (handed) add(out, kDecorate, {handed, kFlat}), add(out, kDecorate, {handed, kLocation, layerAt});
    }
    if (!declared && i.op == kFunction) out.insert(out.end(), declarations.begin(), declarations.end()), declared = true;
    if (i.op == kDecorate && i.count >= 2 && (a[0] == position || a[0] == positionOut)) return;
    if (i.op == kVariable && i.count >= 3 && (a[1] == position || a[1] == positionOut || a[1] == layer)) return;
    if (i.op == kEntryPoint) {
      uint32_t name = 2;
      while (name < i.count && a[name] >> 24) name++;  // up to the word with the last byte
      out.push_back(0);
      const size_t start = out.size() - 1;
      out.insert(out.end(), {kGeometry, entry, 0x6e69616d, 0});  // "main"
      out.insert(out.end(), a + std::min(name + 1, i.count), a + i.count);
      if (handed) out.push_back(handed);
      out[start] = uint32_t(out.size() - start) << 16 | kEntryPoint;
      return;
    }
    if (i.op == kLoad && i.count >= 3 && loaded.count(a[1])) return;
    if (i.op == kExtract && i.count >= 4 && loaded.count(a[2])) {
      const Input& in = loaded[a[2]];
      const uint32_t at = bound++, variable = variableOf[a[2]], whole = i.count > 4 ? bound++ : a[1];
      if (variable == position) add(out, kAccessChain, {pointers[in.element], at, variable, numbers[a[3]], numbers[0]});
      else add(out, kAccessChain, {pointers[in.element], at, variable, numbers[a[3]]});
      add(out, kLoad, {in.element, whole, at});
      if (i.count > 4) {
        out.push_back((i.count) << 16 | kExtract);
        out.insert(out.end(), {a[0], a[1], whole});
        out.insert(out.end(), a + 4, a + i.count);
      }
      return;
    }
    if (i.op == kStore && i.count >= 2 && a[0] == positionOut) {
      const uint32_t at = bound++;
      add(out, kAccessChain, {vec4Out, at, positionOut, numbers[0]});
      return add(out, kStore, {at, a[1]});
    }
    if (i.op == kStore && i.count >= 2 && a[0] == layer) {
      const uint32_t asInt = bound++;
      add(out, kBitcast, {sint, asInt, a[1]});
      add(out, kStore, {layer, asInt});
      if (handed) add(out, kStore, {handed, a[1]});
      return;
    }
    if (i.op == kReturn) add(out, kEndPrimitive, {});
    out.insert(out.end(), a - 1, a + i.count);
  });
  out[3] = bound;
  return out;
}

}  // namespace monarch_vulkan
