// Stands in for libmonarchc.so, which needs Android: takes finished modules and lets the app believe that they were made just now.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <vector>

#include "../../compiler/shared.h"

extern "C" bool monarch_translate(monarch_translation* t) {
  std::vector<std::filesystem::path> files;
  for (auto& e : std::filesystem::directory_iterator(getenv("MONARCH_READY"))) if (e.path().extension() == ".so") files.push_back(e.path());
  for (size_t i = 0; i < files.size(); i++) {
    t->progress(t->self, files[i].filename().c_str(), double(i) / double(files.size()));
    std::filesystem::copy_file(files[i], t->modules / files[i].filename(), std::filesystem::copy_options::overwrite_existing);
    usleep(100'000);
  }
  snprintf(t->result, sizeof t->result, "%zu files copied", files.size());
  return true;
}
