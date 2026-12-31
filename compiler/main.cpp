// monarchc: recompiles a Linux x86-64 executable or library into ARM64 objects.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "emit.h"
#ifdef MONARCH_INSTALL
#include "install.h"
#endif

using namespace monarch;

static int usage() {
  fputs("usage: monarchc <x86-64 ELF> [-o DIR] [--target TRIPLE] [--cpu CPU] [--jobs N]\n"
        "                [--memory=tso|relaxed] [--misaligned FILE] [--needs CONTRACTS]... [--program]\n"
        "                [--draft] [--hot FILE] [--keep-flags] [--junk] [--dump-ir] [--print-hash]\n"
        "Without -o the file is only analysed and a coverage report is printed.\n"
        "--draft translates several times as fast, but the program runs slower; --hot lists the functions that are worth more.\n"
#ifdef MONARCH_INSTALL
        "       monarchc --install MODULES --builtins LIBRARY [--root DIR] [--ready MODULES] [--target TRIPLE] [--jobs N]\n"
        "                [--draft] <program>...\n"
        "Translates programs with all their libraries, as the phone does. After a draft ran, the next call\n"
        "translates the functions again in which it spent its time. --ready has files that were made before.\n"
        "       monarchc --install MODULES --builtins LIBRARY --more ADDRESS [--target TRIPLE] <file>\n"
        "Adds code of one file that the first run did not find.\n"
#endif
        , stderr);
  return 2;
}

int main(int argc, char** argv) try {
  std::string input;
  std::vector<std::string> inputs;
  BuildOptions o;
#ifdef MONARCH_INSTALL
  InstallOptions install;
  uint64_t more = 0;
#endif
  bool printHash = false;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : throw std::runtime_error(a + " needs a value"); };
    if (a == "-o") o.outputDir = value();
    else if (a == "--target") o.triple = value();
    else if (a == "--cpu") o.cpu = value();
    else if (a == "--jobs") o.jobs = std::stoul(value());
    else if (a == "--memory=tso") o.lift.tso = true;
    else if (a == "--memory=relaxed") o.lift.tso = false;
    else if (a == "--misaligned") readMisaligned(value(), o.lift);
    else if (a == "--print-hash") printHash = true;
    else if (a == "--program") o.program = true;
    else if (a == "--needs") o.needs.push_back(value());
    else if (a == "--keep-flags") o.lift.keepFlags = true;
    else if (a == "--junk") o.lift.junk = true;
    else if (a == "--dump-ir") o.dumpIr = true;
    else if (a == "--draft") o.draft = true;
    else if (a == "--hot") readHot(value(), o.hot);
#ifdef MONARCH_INSTALL
    else if (a == "--install") install.modules = value();
    else if (a == "--root") install.root = value();
    else if (a == "--ready") install.ready = value();
    else if (a == "--builtins") install.builtins = value();
    else if (a == "--more") more = std::stoull(value(), nullptr, 16);
#endif
    else if (a[0] == '-') return usage();
    else inputs.push_back(a);
  }
#ifdef MONARCH_INSTALL
  if (!install.modules.empty() && !inputs.empty()) {
    install.build = o;
    if (more) return installPiece(inputs[0], more, install), 0;
    std::mutex busy;
    int shown = -1;
    install.progress = [&](const std::string& file, double done) {
      std::lock_guard lock(busy);
      if (int(100 * done) > shown) printf("%3d%% %s\n", shown = int(100 * done), file.c_str());
      fflush(stdout);
    };
    auto r = monarch::install(inputs, install);
    printf("%zu files, %zu translated now, %llu x86 instructions, %zu functions translated again, %.1f s\n", r.files, r.built, (unsigned long long)r.instructions, r.refined, r.seconds);
    return 0;
  }
#endif
  if (inputs.size() != 1) return usage();
  input = inputs[0];
  ElfImage img(input);
  if (printHash) { printf("%016llx\n", (unsigned long long)img.fileHash()); return 0; }
  auto r = build(img, o);
  auto pct = [](size_t a, size_t b) { return b ? 100.0 * a / b : 0.0; };
  printf("functions   %zu, translated %zu (%.2f%%)\n", r.functions, r.lifted, pct(r.lifted, r.functions));
  printf("contracts   %zu functions proven, %zu pieces of other functions, %zu entries from unknown callers\n", r.proven, r.dropped, r.entries);
  printf("            on average %.1f registers in, %.1f out\n", r.averageIn, r.averageOut);
  if (r.imports) printf("imports     the contract of %zu of %zu functions from other files is known\n", r.expected, r.imports);
  printf("x86 code    %llu instructions\n", (unsigned long long)r.stats.instructions);
  size_t mem = r.stats.heap + r.stats.stack + r.stats.constant;
  printf("memory      %zu operands: %.1f%% ordered, %.1f%% private stack, %.1f%% constant\n", mem, pct(r.stats.heap, mem), pct(r.stats.stack, mem), pct(r.stats.constant, mem));
  if (o.draft) printf("draft       %zu functions have quick code\n", r.drafts);
  if (r.stats.misaligned) printf("profile     %llu operands built for misaligned addresses\n", (unsigned long long)r.stats.misaligned);
  printf("jump tables %llu of %llu indirect jumps resolved, %llu import stubs\n", (unsigned long long)r.stats.resolvedJumps, (unsigned long long)r.stats.indirectJumps, (unsigned long long)r.stats.importStubs);
  if (img.skippedRelocations && !o.program) printf("warning     %zu thread-local, ifunc or copy relocations are not applied\n", img.skippedRelocations);
  printf("time        %.1f s\n", r.seconds);
  std::vector<std::pair<std::string, BuildReport::Failure>> f(r.failures.begin(), r.failures.end());
  std::sort(f.begin(), f.end(), [](auto& a, auto& b) { return a.second.functions > b.second.functions; });
  if (!f.empty()) puts("only partly translated, by first unsupported instruction:");
  for (size_t i = 0; i < f.size() && i < 25; i++) printf("  %6zu  %s, for example at 0x%llx\n", f[i].second.functions, f[i].first.c_str(), (unsigned long long)f[i].second.example);
  return 0;
} catch (std::exception& e) {
  fprintf(stderr, "monarchc: %s\n", e.what());
  return 1;
}
