#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Which functions of a draft get better code. The app asks this too, without all of monarchc.
namespace monarch {

// The functions of a draft that deserve better code after the program ran, those with the most
// work first. `path` is written by writeCounts() in the runtime: the processor time of the
// program in milliseconds, then functions and the instructions they executed, sorted by those.
std::vector<uint64_t> busyFunctions(const std::string& path);

// Whether install() has functions to translate again in this folder.
bool hasBusyFunctions(const std::string& modules);

// Functions, one per line, each starting with its address in hexadecimal digits.
std::string listOf(const std::vector<uint64_t>& functions);
std::vector<uint64_t> readList(const std::string& path);

}  // namespace monarch
