// Games for PCs bring their textures block compressed (BC1 to BC7). The drivers of
// many phones do not take them. Then this part of the bridge says that they do, makes
// plain images of them, and unpacks the blocks on the way from the game's buffer.
//
// When a game records a copy, the blocks may not be in its buffer yet, but they have
// to be when it submits the commands. So the recorded copy reads from a buffer of the
// bridge, which is filled at the submission.
#include "driver.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "blocks.h"

namespace monarch_vulkan {
namespace {

using monarch_blocks::Kind;

struct Format { Kind kind; VkFormat plain; };
Format of(VkFormat f) {
  switch (f) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return {Kind::Bc1Opaque, VK_FORMAT_R8G8B8A8_UNORM};
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return {Kind::Bc1Opaque, VK_FORMAT_R8G8B8A8_SRGB};
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return {Kind::Bc1, VK_FORMAT_R8G8B8A8_UNORM};
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return {Kind::Bc1, VK_FORMAT_R8G8B8A8_SRGB};
    case VK_FORMAT_BC2_UNORM_BLOCK: return {Kind::Bc2, VK_FORMAT_R8G8B8A8_UNORM};
    case VK_FORMAT_BC2_SRGB_BLOCK: return {Kind::Bc2, VK_FORMAT_R8G8B8A8_SRGB};
    case VK_FORMAT_BC3_UNORM_BLOCK: return {Kind::Bc3, VK_FORMAT_R8G8B8A8_UNORM};
    case VK_FORMAT_BC3_SRGB_BLOCK: return {Kind::Bc3, VK_FORMAT_R8G8B8A8_SRGB};
    case VK_FORMAT_BC4_UNORM_BLOCK: return {Kind::Bc4, VK_FORMAT_R8_UNORM};
    case VK_FORMAT_BC4_SNORM_BLOCK: return {Kind::Bc4Signed, VK_FORMAT_R8_SNORM};
    case VK_FORMAT_BC5_UNORM_BLOCK: return {Kind::Bc5, VK_FORMAT_R8G8_UNORM};
    case VK_FORMAT_BC5_SNORM_BLOCK: return {Kind::Bc5Signed, VK_FORMAT_R8G8_SNORM};
    case VK_FORMAT_BC6H_UFLOAT_BLOCK: return {Kind::Bc6, VK_FORMAT_R16G16B16A16_SFLOAT};
    case VK_FORMAT_BC6H_SFLOAT_BLOCK: return {Kind::Bc6Signed, VK_FORMAT_R16G16B16A16_SFLOAT};
    case VK_FORMAT_BC7_UNORM_BLOCK: return {Kind::Bc7, VK_FORMAT_R8G8B8A8_UNORM};
    case VK_FORMAT_BC7_SRGB_BLOCK: return {Kind::Bc7, VK_FORMAT_R8G8B8A8_SRGB};
    default: return {Kind::None, f};
  }
}

std::atomic<bool> g_on = false;

template <class T> T at(uint64_t v) { return reinterpret_cast<T>(v); }
template <class T> uint64_t key(T handle) { return uint64_t(handle); }

// Something a game may do and this bridge can't yet. Said once each.
void cannot(std::atomic<bool>& told, const char* what) {
  if (!told.exchange(true)) fprintf(stderr, "monarch: compressed textures: %s\n", what);
}

// ---- what the program has made

struct Device { VkPhysicalDeviceMemoryProperties memory; };
struct Memory { VkDevice device; uint8_t* mapped; };  // stays mapped from the first time on
struct Buffer { VkDevice device; uint64_t memory; VkDeviceSize offset; };
struct Image { VkDevice device; Kind kind; uint32_t layers; };

// A buffer of the bridge with unpacked pixels on their way to an image.
struct Space {
  VkDevice device;
  VkBuffer buffer;
  VkDeviceMemory memory;
  VkDeviceSize size, used;
  uint8_t* mapped;
};
struct Copy {
  Kind kind;
  uint64_t buffer;
  VkDeviceSize offset, step, slice;  // of the blocks: from row to row, from picture to picture
  uint32_t width, height, pictures;
  uint8_t* pixels;
};
struct Commands {
  VkDevice device;
  uint64_t pool;
  std::vector<Space> spaces;
  std::vector<Copy> copies;
  std::vector<uint64_t> others;  // command buffers that it executes
};

std::mutex g_busy;
std::unordered_map<uint64_t, Device> g_devices;
std::unordered_map<uint64_t, Memory> g_memories;  // only what the processor can reach
std::unordered_map<uint64_t, Buffer> g_buffers;
std::unordered_map<uint64_t, Image> g_images;     // only compressed ones
std::unordered_map<uint64_t, Commands> g_commands;
std::vector<Space> g_free;

VkResult mapWhole(uint64_t memory, Memory& m) {
  if (m.mapped) return VK_SUCCESS;
  void* p;
  VkResult r = VK(vkMapMemory)(m.device, VkDeviceMemory(memory), 0, VK_WHOLE_SIZE, 0, &p);
  if (r == VK_SUCCESS) m.mapped = static_cast<uint8_t*>(p);
  return r;
}

void destroy(const Space& s) {
  VK(vkDestroyBuffer)(s.device, s.buffer, nullptr);
  VK(vkFreeMemory)(s.device, s.memory, nullptr);
}

bool makeSpace(VkDevice device, VkDeviceSize size, Space& s) {
  s = {device, VK_NULL_HANDLE, VK_NULL_HANDLE, size, 0, nullptr};
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  if (VK(vkCreateBuffer)(device, &info, nullptr, &s.buffer)) return false;
  VkMemoryRequirements need;
  VK(vkGetBufferMemoryRequirements)(device, s.buffer, &need);
  const auto& types = g_devices[key(device)].memory;
  constexpr VkMemoryPropertyFlags kReachable = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  for (uint32_t t = 0; t < types.memoryTypeCount; t++) {
    if (!(need.memoryTypeBits >> t & 1) || (types.memoryTypes[t].propertyFlags & kReachable) != kReachable) continue;
    VkMemoryAllocateInfo allocate = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, need.size, t};
    if (VK(vkAllocateMemory)(device, &allocate, nullptr, &s.memory)) continue;
    void* p;
    if (!VK(vkBindBufferMemory)(device, s.buffer, s.memory, 0) && !VK(vkMapMemory)(device, s.memory, 0, VK_WHOLE_SIZE, 0, &p)) return s.mapped = static_cast<uint8_t*>(p), true;
    VK(vkFreeMemory)(device, s.memory, nullptr);
    break;
  }
  VK(vkDestroyBuffer)(device, s.buffer, nullptr);
  return false;
}

// Room in the last space of a command buffer, else in a free one, else in a new one.
Space* room(Commands& c, VkDeviceSize size) {
  constexpr VkDeviceSize kSmallest = 1 << 20;
  if (!c.spaces.empty() && c.spaces.back().size - c.spaces.back().used >= size) return &c.spaces.back();
  auto best = g_free.end();
  for (auto s = g_free.begin(); s != g_free.end(); ++s) if (s->device == c.device && s->size >= size && (best == g_free.end() || s->size < best->size)) best = s;
  Space s;
  if (best != g_free.end()) {
    s = *best;
    s.used = 0;
    g_free.erase(best);
  } else {
    VkDeviceSize whole = kSmallest;
    while (whole < size) whole *= 2;
    if (!makeSpace(c.device, whole, s)) return nullptr;
  }
  return &c.spaces.emplace_back(s);
}

// The commands were carried out or never will be: the program may only now forget them.
void forget(Commands& c) {
  constexpr VkDeviceSize kKept = 64 << 20;
  g_free.insert(g_free.end(), c.spaces.begin(), c.spaces.end());
  VkDeviceSize all = 0;
  for (auto& s : g_free) all += s.size;
  while (all > kKept) all -= g_free.front().size, destroy(g_free.front()), g_free.erase(g_free.begin());
  c.spaces.clear(), c.copies.clear(), c.others.clear();
}

template <class Map, class F> void eraseIf(Map& map, F f) { std::erase_if(map, [&](auto& entry) { return f(entry.second); }); }

void forgetDevice(VkDevice device) {
  std::lock_guard lock(g_busy);
  for (auto& [_, c] : g_commands) if (c.device == device) for (auto& s : c.spaces) destroy(s);
  std::erase_if(g_free, [&](auto& s) { return s.device == device && (destroy(s), true); });
  auto here = [&](auto& entry) { return entry.device == device; };
  eraseIf(g_commands, here), eraseIf(g_memories, here), eraseIf(g_buffers, here), eraseIf(g_images, here);
  g_devices.erase(key(device));
}

// ---- unpacking

struct Picture { Kind kind; const uint8_t* blocks; size_t step; uint32_t width, height; uint8_t* pixels; };

void unpackAll(std::vector<Picture>& pictures) {
  // In parts of about the same size for up to four processors.
  constexpr size_t kPart = 256 << 10;
  std::vector<Picture> parts;
  for (auto& p : pictures) {
    const size_t row = p.width * monarch_blocks::pixelSize(p.kind);
    const uint32_t rows = std::max<uint32_t>(4, uint32_t(kPart / row) & ~3u);
    for (uint32_t y = 0; y < p.height; y += rows) parts.push_back({p.kind, p.blocks + y / 4 * p.step, p.step, p.width, std::min(rows, p.height - y), p.pixels + y * row});
  }
  std::atomic<size_t> next = 0;
  auto work = [&] { for (size_t i; (i = next++) < parts.size();) monarch_blocks::unpack(parts[i].kind, parts[i].blocks, parts[i].step, parts[i].width, parts[i].height, parts[i].pixels); };
  std::vector<std::thread> helpers;
  for (size_t i = 1; i < std::min<size_t>(4, parts.size() / 2); i++) helpers.emplace_back(work);
  work();
  for (auto& h : helpers) h.join();
}

void collect(uint64_t commands, std::vector<Picture>& pictures) {
  auto c = g_commands.find(commands);
  if (c == g_commands.end()) return;
  for (auto& copy : c->second.copies) {
    auto b = g_buffers.find(copy.buffer);
    auto m = b == g_buffers.end() ? g_memories.end() : g_memories.find(b->second.memory);
    if (m == g_memories.end() || mapWhole(m->first, m->second)) {
      static std::atomic<bool> told;
      cannot(told, "one comes from memory that the processor can't read");
      continue;
    }
    const uint8_t* blocks = m->second.mapped + b->second.offset + copy.offset;
    const size_t size = size_t(copy.width) * copy.height * monarch_blocks::pixelSize(copy.kind);
    for (uint32_t i = 0; i < copy.pictures; i++) pictures.push_back({copy.kind, blocks + i * copy.slice, copy.step, copy.width, copy.height, copy.pixels + i * size});
  }
  for (uint64_t other : c->second.others) collect(other, pictures);
}

template <class F> void onSubmit(F each) {
  std::vector<Picture> pictures;
  {
    std::lock_guard lock(g_busy);
    each([&](VkCommandBuffer c) { collect(key(c), pictures); });
  }
  if (!pictures.empty()) unpackAll(pictures);
}

// ---- recording

bool copyToImage(VkCommandBuffer commands, VkBuffer from, VkImage to, VkImageLayout layout, std::vector<VkBufferImageCopy> regions) {
  std::lock_guard lock(g_busy);
  auto image = g_images.find(key(to));
  auto c = g_commands.find(key(commands));
  if (image == g_images.end() || c == g_commands.end()) return false;
  const Kind kind = image->second.kind;
  const size_t pixel = monarch_blocks::pixelSize(kind), block = monarch_blocks::blockSize(kind);
  std::vector<Copy> copies;
  VkDeviceSize size = 0;
  for (auto& r : regions) {
    if (r.imageSubresource.layerCount == VK_REMAINING_ARRAY_LAYERS) r.imageSubresource.layerCount = image->second.layers - r.imageSubresource.baseArrayLayer;
    const VkExtent3D e = r.imageExtent;
    const VkDeviceSize step = ((r.bufferRowLength ? r.bufferRowLength : e.width) + 3) / 4 * block;
    const VkDeviceSize slice = ((r.bufferImageHeight ? r.bufferImageHeight : e.height) + 3) / 4 * step;
    const uint32_t pictures = e.depth * r.imageSubresource.layerCount;
    copies.push_back({kind, key(from), r.bufferOffset, step, slice, e.width, e.height, pictures, nullptr});
    r.bufferOffset = size;
    r.bufferRowLength = r.bufferImageHeight = 0;
    size += (VkDeviceSize(e.width) * e.height * pictures * pixel + 255) & ~VkDeviceSize(255);
  }
  Space* space = room(c->second, size);
  if (!space) {
    static std::atomic<bool> told;
    return cannot(told, "no memory to unpack one"), true;
  }
  for (size_t i = 0; i < regions.size(); i++) {
    regions[i].bufferOffset += space->used;
    copies[i].pixels = space->mapped + regions[i].bufferOffset;
  }
  space->used += size;
  c->second.copies.insert(c->second.copies.end(), copies.begin(), copies.end());
  VK(vkCmdCopyBufferToImage)(commands, space->buffer, to, layout, uint32_t(regions.size()), regions.data());
  return true;
}

bool isPacked(VkImage image) {
  std::lock_guard lock(g_busy);
  return g_images.count(key(image));
}

bool copyBetween(VkImage from, VkImage to) {
  if (isPacked(from) == isPacked(to)) return false;
  static std::atomic<bool> told;
  return cannot(told, "the program copies between a compressed and a plain image, that is not done yet"), true;
}

bool copyToBuffer(VkImage from) {
  if (!isPacked(from)) return false;
  static std::atomic<bool> told;
  return cannot(told, "the program reads one back, that is not done yet"), true;
}

// ---- images and what the driver says about formats

struct PlainImage {
  VkImageCreateInfo info;
  explicit PlainImage(const VkImageCreateInfo& from) : info(from) {
    info.format = of(from.format).plain;
    info.pNext = withoutBlocks(info.pNext);
    info.flags &= ~VkImageCreateFlags(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT);
  }
  PlainImage() : info() {}
  const void* withoutBlocks(const void* chain) {
    return chain_.copy(chain, [&](VkBaseOutStructure* s) {
      if (s->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) return;
      auto* list = reinterpret_cast<VkImageFormatListCreateInfo*>(s);
      formats_.assign(list->pViewFormats, list->pViewFormats + list->viewFormatCount);
      for (auto& f : formats_) f = of(f).plain;
      list->pViewFormats = formats_.data();
    });
  }

 private:
  Chain chain_;
  std::vector<VkFormat> formats_;
};

// What games may do with a compressed image, less than with the plain one behind it.
constexpr VkFormatFeatureFlags kUses = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                       VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
void limit(VkFormatProperties& p) { p = {0, p.optimalTilingFeatures & kUses, 0}; }

VkResult createDevice(const uint64_t* a) {
  VkDeviceCreateInfo info = *at<const VkDeviceCreateInfo*>(a[1]);
  VkPhysicalDeviceFeatures features;
  if (info.pEnabledFeatures) {
    features = *info.pEnabledFeatures;
    features.textureCompressionBC = VK_FALSE;
    info.pEnabledFeatures = &features;
  }
  Chain chain;
  info.pNext = chain.copy(info.pNext, [](VkBaseOutStructure* s) {
    if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) reinterpret_cast<VkPhysicalDeviceFeatures2*>(s)->features.textureCompressionBC = VK_FALSE;
  });
  auto* made = at<VkDevice*>(a[3]);
  VkResult r = VK(vkCreateDevice)(at<VkPhysicalDevice>(a[0]), &info, nullptr, made);
  if (r == VK_SUCCESS) {
    std::lock_guard lock(g_busy);
    VK(vkGetPhysicalDeviceMemoryProperties)(at<VkPhysicalDevice>(a[0]), &g_devices[key(*made)].memory);
  }
  return r;
}

VkResult createImage(const uint64_t* a) {
  auto& info = *at<const VkImageCreateInfo*>(a[1]);
  auto* made = at<VkImage*>(a[3]);
  const Kind kind = of(info.format).kind;
  if (kind == Kind::None) return VK(vkCreateImage)(at<VkDevice>(a[0]), &info, nullptr, made);
  PlainImage plain(info);
  VkResult r = VK(vkCreateImage)(at<VkDevice>(a[0]), &plain.info, nullptr, made);
  if (r == VK_SUCCESS) {
    std::lock_guard lock(g_busy);
    g_images[key(*made)] = {at<VkDevice>(a[0]), kind, info.arrayLayers};
  }
  return r;
}

// ---- memory: once mapped it stays so, because the bridge reads what the program has written

VkResult allocateMemory(const uint64_t* a) {
  auto& info = *at<const VkMemoryAllocateInfo*>(a[1]);
  auto* made = at<VkDeviceMemory*>(a[3]);
  VkResult r = VK(vkAllocateMemory)(at<VkDevice>(a[0]), &info, nullptr, made);
  if (r == VK_SUCCESS) {
    std::lock_guard lock(g_busy);
    auto& types = g_devices[a[0]].memory;
    if (types.memoryTypes[info.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) g_memories[key(*made)] = {at<VkDevice>(a[0]), nullptr};
  }
  return r;
}

bool mapMemory(uint64_t memory, VkDeviceSize offset, void** out, uint64_t& result) {
  std::lock_guard lock(g_busy);
  auto m = g_memories.find(memory);
  if (m == g_memories.end()) return false;
  const VkResult r = mapWhole(memory, m->second);
  if (r == VK_SUCCESS) *out = m->second.mapped + offset;
  return result = uint64_t(r), true;
}

bool isKept(uint64_t memory) {
  std::lock_guard lock(g_busy);
  return g_memories.count(memory);
}

}  // namespace

void lookForTextures(VkInstance instance) {
  static std::mutex once;
  std::lock_guard lock(once);
  if (g_on) return;
  const char* wish = getenv("MONARCH_BC");  // for tests: "unpack" also where the driver has them
  VkPhysicalDevice devices[8];
  uint32_t count = 8;
  VK(vkEnumeratePhysicalDevices)(instance, &count, devices);
  bool missing = wish && !strcmp(wish, "unpack");
  for (uint32_t i = 0; i < count; i++) {
    VkPhysicalDeviceFeatures features;
    VK(vkGetPhysicalDeviceFeatures)(devices[i], &features);
    missing |= !features.textureCompressionBC;
  }
  if (!missing) return;
  fprintf(stderr, "monarch: compressed textures (BC) are unpacked by Monarch, not by the video driver\n");
  g_on = true;
}

bool callForTextures(uint32_t function, const uint64_t* a, uint64_t& result) {
  if (!g_on.load(std::memory_order_relaxed)) return false;
  result = 0;
  switch (function) {
    case k_vkGetPhysicalDeviceFeatures:
      VK(vkGetPhysicalDeviceFeatures)(at<VkPhysicalDevice>(a[0]), at<VkPhysicalDeviceFeatures*>(a[1]));
      return at<VkPhysicalDeviceFeatures*>(a[1])->textureCompressionBC = VK_TRUE, true;
    case k_vkGetPhysicalDeviceFeatures2: case k_vkGetPhysicalDeviceFeatures2KHR:
      reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(driverFunction(function))(at<VkPhysicalDevice>(a[0]), at<VkPhysicalDeviceFeatures2*>(a[1]));
      return at<VkPhysicalDeviceFeatures2*>(a[1])->features.textureCompressionBC = VK_TRUE, true;
    case k_vkGetPhysicalDeviceFormatProperties: {
      const Format f = of(VkFormat(a[1]));
      if (f.kind == Kind::None) return false;
      auto& p = *at<VkFormatProperties*>(a[2]);
      VK(vkGetPhysicalDeviceFormatProperties)(at<VkPhysicalDevice>(a[0]), f.plain, &p);
      return limit(p), true;
    }
    case k_vkGetPhysicalDeviceFormatProperties2: case k_vkGetPhysicalDeviceFormatProperties2KHR: {
      const Format f = of(VkFormat(a[1]));
      if (f.kind == Kind::None) return false;
      auto& p = *at<VkFormatProperties2*>(a[2]);
      reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(driverFunction(function))(at<VkPhysicalDevice>(a[0]), f.plain, &p);
      limit(p.formatProperties);
      for (auto* s = static_cast<VkBaseOutStructure*>(p.pNext); s; s = s->pNext) {
        if (s->sType != VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) continue;
        auto& more = *reinterpret_cast<VkFormatProperties3*>(s);
        more.linearTilingFeatures = more.bufferFeatures = 0;
        more.optimalTilingFeatures &= kUses;
      }
      return true;
    }
    case k_vkGetPhysicalDeviceImageFormatProperties: {
      const Format f = of(VkFormat(a[1]));
      if (f.kind == Kind::None) return false;
      const VkImageCreateFlags flags = VkImageCreateFlags(a[5]) & ~VkImageCreateFlags(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT);
      result = uint64_t(VK(vkGetPhysicalDeviceImageFormatProperties)(at<VkPhysicalDevice>(a[0]), f.plain, VkImageType(a[2]), VkImageTiling(a[3]), VkImageUsageFlags(a[4]), flags, at<VkImageFormatProperties*>(a[6])));
      return true;
    }
    case k_vkGetPhysicalDeviceImageFormatProperties2: case k_vkGetPhysicalDeviceImageFormatProperties2KHR: {
      VkPhysicalDeviceImageFormatInfo2 info = *at<const VkPhysicalDeviceImageFormatInfo2*>(a[1]);
      const Format f = of(info.format);
      if (f.kind == Kind::None) return false;
      PlainImage plain;
      info.pNext = plain.withoutBlocks(info.pNext);
      info.format = f.plain;
      info.flags &= ~VkImageCreateFlags(VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT);
      result = uint64_t(reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(driverFunction(function))(at<VkPhysicalDevice>(a[0]), &info, at<VkImageFormatProperties2*>(a[2])));
      return true;
    }

    case k_vkCreateDevice: return result = uint64_t(createDevice(a)), true;
    case k_vkDestroyDevice: forgetDevice(at<VkDevice>(a[0])); return false;

    case k_vkCreateImage: return result = uint64_t(createImage(a)), true;
    case k_vkDestroyImage: {
      std::lock_guard lock(g_busy);
      return g_images.erase(a[1]), false;
    }
    case k_vkCreateImageView: {
      VkImageViewCreateInfo info = *at<const VkImageViewCreateInfo*>(a[1]);
      if (of(info.format).kind == Kind::None) return false;
      info.format = of(info.format).plain;
      return result = uint64_t(VK(vkCreateImageView)(at<VkDevice>(a[0]), &info, nullptr, at<VkImageView*>(a[3]))), true;
    }
    case k_vkGetDeviceImageMemoryRequirements: case k_vkGetDeviceImageMemoryRequirementsKHR: {
      VkDeviceImageMemoryRequirements info = *at<const VkDeviceImageMemoryRequirements*>(a[1]);
      if (of(info.pCreateInfo->format).kind == Kind::None) return false;
      PlainImage plain(*info.pCreateInfo);
      info.pCreateInfo = &plain.info;
      return reinterpret_cast<PFN_vkGetDeviceImageMemoryRequirements>(driverFunction(function))(at<VkDevice>(a[0]), &info, at<VkMemoryRequirements2*>(a[2])), true;
    }

    case k_vkAllocateMemory: return result = uint64_t(allocateMemory(a)), true;
    case k_vkFreeMemory: {
      std::lock_guard lock(g_busy);
      return g_memories.erase(a[1]), false;
    }
    case k_vkMapMemory: return mapMemory(a[1], a[2], at<void**>(a[5]), result);
    case k_vkMapMemory2KHR: {
      auto& info = *at<const VkMemoryMapInfoKHR*>(a[1]);
      return mapMemory(key(info.memory), info.offset, at<void**>(a[2]), result);
    }
    case k_vkUnmapMemory: return isKept(a[1]);
    case k_vkUnmapMemory2KHR: return isKept(key(at<const VkMemoryUnmapInfoKHR*>(a[1])->memory));
    case k_vkBindBufferMemory: {
      std::lock_guard lock(g_busy);
      return g_buffers[a[1]] = {at<VkDevice>(a[0]), a[2], a[3]}, false;
    }
    case k_vkBindBufferMemory2: case k_vkBindBufferMemory2KHR: {
      std::lock_guard lock(g_busy);
      auto* binds = at<const VkBindBufferMemoryInfo*>(a[2]);
      for (uint32_t i = 0; i < uint32_t(a[1]); i++) g_buffers[key(binds[i].buffer)] = {at<VkDevice>(a[0]), key(binds[i].memory), binds[i].memoryOffset};
      return false;
    }
    case k_vkDestroyBuffer: {
      std::lock_guard lock(g_busy);
      return g_buffers.erase(a[1]), false;
    }

    case k_vkAllocateCommandBuffers: {
      auto& info = *at<const VkCommandBufferAllocateInfo*>(a[1]);
      auto* made = at<VkCommandBuffer*>(a[2]);
      result = uint64_t(VK(vkAllocateCommandBuffers)(at<VkDevice>(a[0]), &info, made));
      std::lock_guard lock(g_busy);
      if (!result) for (uint32_t i = 0; i < info.commandBufferCount; i++) g_commands[key(made[i])] = {at<VkDevice>(a[0]), key(info.commandPool), {}, {}, {}};
      return true;
    }
    case k_vkBeginCommandBuffer: case k_vkResetCommandBuffer: {
      std::lock_guard lock(g_busy);
      if (auto c = g_commands.find(a[0]); c != g_commands.end()) forget(c->second);
      return false;
    }
    case k_vkFreeCommandBuffers: {
      std::lock_guard lock(g_busy);
      auto* list = at<const VkCommandBuffer*>(a[3]);
      for (uint32_t i = 0; i < uint32_t(a[2]); i++) if (auto c = g_commands.find(key(list[i])); c != g_commands.end()) forget(c->second), g_commands.erase(c);
      return false;
    }
    case k_vkResetCommandPool: case k_vkDestroyCommandPool: {
      std::lock_guard lock(g_busy);
      for (auto& [_, c] : g_commands) if (c.pool == a[1]) forget(c);
      if (function == k_vkDestroyCommandPool) eraseIf(g_commands, [&](auto& c) { return c.pool == a[1]; });
      return false;
    }
    case k_vkCmdExecuteCommands: {
      std::lock_guard lock(g_busy);
      auto* list = at<const VkCommandBuffer*>(a[2]);
      if (auto c = g_commands.find(a[0]); c != g_commands.end()) for (uint32_t i = 0; i < uint32_t(a[1]); i++) c->second.others.push_back(key(list[i]));
      return false;
    }

    case k_vkCmdCopyBufferToImage: {
      auto* regions = at<const VkBufferImageCopy*>(a[5]);
      return copyToImage(at<VkCommandBuffer>(a[0]), VkBuffer(a[1]), VkImage(a[2]), VkImageLayout(a[3]), {regions, regions + uint32_t(a[4])});
    }
    case k_vkCmdCopyBufferToImage2: case k_vkCmdCopyBufferToImage2KHR: {
      auto& info = *at<const VkCopyBufferToImageInfo2*>(a[1]);
      std::vector<VkBufferImageCopy> regions;
      for (uint32_t i = 0; i < info.regionCount; i++) {
        auto& r = info.pRegions[i];
        regions.push_back({r.bufferOffset, r.bufferRowLength, r.bufferImageHeight, r.imageSubresource, r.imageOffset, r.imageExtent});
      }
      return copyToImage(at<VkCommandBuffer>(a[0]), info.srcBuffer, info.dstImage, info.dstImageLayout, std::move(regions));
    }
    case k_vkCmdCopyImage: return copyBetween(VkImage(a[1]), VkImage(a[3]));
    case k_vkCmdCopyImage2: case k_vkCmdCopyImage2KHR: return copyBetween(at<const VkCopyImageInfo2*>(a[1])->srcImage, at<const VkCopyImageInfo2*>(a[1])->dstImage);
    case k_vkCmdCopyImageToBuffer: return copyToBuffer(VkImage(a[1]));
    case k_vkCmdCopyImageToBuffer2: case k_vkCmdCopyImageToBuffer2KHR: return copyToBuffer(at<const VkCopyImageToBufferInfo2*>(a[1])->srcImage);

    case k_vkQueueSubmit:
      onSubmit([&](auto look) {
        auto* submits = at<const VkSubmitInfo*>(a[2]);
        for (uint32_t i = 0; i < uint32_t(a[1]); i++) for (uint32_t c = 0; c < submits[i].commandBufferCount; c++) look(submits[i].pCommandBuffers[c]);
      });
      return false;
    case k_vkQueueSubmit2: case k_vkQueueSubmit2KHR:
      onSubmit([&](auto look) {
        auto* submits = at<const VkSubmitInfo2*>(a[2]);
        for (uint32_t i = 0; i < uint32_t(a[1]); i++) for (uint32_t c = 0; c < submits[i].commandBufferInfoCount; c++) look(submits[i].pCommandBufferInfos[c].commandBuffer);
      });
      return false;
  }
  return false;
}

}  // namespace monarch_vulkan
