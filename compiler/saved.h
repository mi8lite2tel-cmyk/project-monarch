#pragma once
#include <string>

#include "contracts.h"

namespace monarch {

// The result of deriveContracts() as a file. With it a few functions of a program can be
// translated again without looking at all the others, which takes most of the time of a draft.
void saveContracts(const Contracts&, const std::string& path);
Contracts loadContracts(const std::string& path);

}  // namespace monarch
