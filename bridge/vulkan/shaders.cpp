// The drivers of PCs forgive what others may not. Three things that the shaders of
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
#include "shaders.h"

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

}  // namespace monarch_vulkan
