// Block compressed textures (BC1 to BC7), as games for PCs bring them, made into
// plain pixels on the processor.
#pragma once
#include <cstddef>
#include <cstdint>

namespace monarch_blocks {

enum class Kind : uint8_t { None, Bc1Opaque, Bc1, Bc2, Bc3, Bc4, Bc4Signed, Bc5, Bc5Signed, Bc6, Bc6Signed, Bc7 };

constexpr size_t blockSize(Kind k) { return k == Kind::Bc1Opaque || k == Kind::Bc1 || k == Kind::Bc4 || k == Kind::Bc4Signed ? 8 : 16; }

// Bytes of an unpacked pixel: 1 or 2 channels of 8 bits, 4 of 8 bits, or 4 half precision numbers.
constexpr size_t pixelSize(Kind k) {
  switch (k) {
    case Kind::Bc4: case Kind::Bc4Signed: return 1;
    case Kind::Bc5: case Kind::Bc5Signed: return 2;
    case Kind::Bc6: case Kind::Bc6Signed: return 8;
    default: return 4;
  }
}

// One picture of width x height pixels. The rows of blocks lie `step` bytes apart, the pixels
// without gaps. Neither side has to be a multiple of 4.
void unpack(Kind kind, const uint8_t* blocks, size_t step, uint32_t width, uint32_t height, uint8_t* pixels);

}  // namespace monarch_blocks
