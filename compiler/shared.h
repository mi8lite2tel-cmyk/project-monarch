#pragma once
#include <cstddef>
#include <cstdint>

// monarchc as a library, for an app that translates by itself. The app opens it only for
// that: it is much larger than everything else in the app.
struct monarch_translation {
  const char* const* programs;
  size_t count;
  const char *root, *modules, *ready, *builtins;  // as in install.h
  // The file at work and how much of everything is done, 0 to 1. Any thread may call it.
  void (*progress)(void* self, const char* file, double done);
  void* self;
  char result[512];  // one line: what was done, or what went wrong
};
extern "C" bool monarch_translate(monarch_translation*);  // false if it went wrong
// Adds the code at `address` of a program or library that is running: nothing had led there before.
extern "C" bool monarch_translate_piece(const char* file, uint64_t address, const char* modules, const char* builtins, char* why, size_t size);
