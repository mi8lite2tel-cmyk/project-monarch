#include "shared.h"

#include <llvm/Support/Signals.h>

#include <cstdio>
#include <exception>

#include "install.h"

extern "C" __attribute__((visibility("default"))) bool monarch_translate(monarch_translation* t) try {
  // The linker removes unfinished files when a signal ends it. The app needs its own handlers afterwards.
  struct Signals { ~Signals() { llvm::sys::unregisterHandlers(); } } signals;
  monarch::InstallOptions o;
  o.build.triple = "aarch64-linux-android30";
  o.build.draft = true;
  o.root = t->root;
  o.modules = t->modules;
  o.ready = t->ready;
  o.builtins = t->builtins;
  o.progress = [t](const std::string& file, double done) { t->progress(t->self, file.c_str(), done); };
  const auto r = monarch::install({t->programs, t->programs + t->count}, o);
  snprintf(t->result, sizeof t->result, "%zu of %zu files translated, %llu x86 instructions, %zu functions translated again, %.1f s", r.built, r.files, static_cast<unsigned long long>(r.instructions), r.refined, r.seconds);
  return true;
} catch (const std::exception& e) {
  snprintf(t->result, sizeof t->result, "%s", e.what());
  return false;
}
