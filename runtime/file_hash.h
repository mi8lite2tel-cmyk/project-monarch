// Identifies the x86 file a recompiled module belongs to.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t monarch_file_hash(const void* data, size_t size) {
  const uint8_t* p = (const uint8_t*)data;
  uint64_t h = 0xcbf29ce484222325u ^ size;
  for (; size >= 8; p += 8, size -= 8) {
    uint64_t v;
    memcpy(&v, p, 8);
    h = (h ^ v) * 0x9e3779b97f4a7c15u;
    h ^= h >> 32;
  }
  for (; size; p++, size--) h = (h ^ *p) * 0x100000001b3u;
  return h ^ h >> 29;
}
