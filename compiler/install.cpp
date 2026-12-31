#include "install.h"

#include <dlfcn.h>
#include <elf.h>
#include <llvm/Support/raw_ostream.h>
#include <lld/Common/Driver.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "../runtime/file_hash.h"
#include "busy.h"
#include "parallel.h"

LLD_HAS_DRIVER(elf)

namespace fs = std::filesystem;

namespace monarch {
namespace {

// ---- which files belong to a program

// What the system loader reads of a file.
struct Linked {
  std::string path, name;  // name: DT_SONAME
  std::vector<std::string> needed, searched;
  uint64_t code = 0;       // bytes of it
};

Linked readLinked(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + path);
  const uint64_t size = fs::file_size(path);
  auto bytes = [&](uint64_t at, uint64_t n) {
    if (at > size || n > size - at) throw std::runtime_error(path + ": truncated ELF file");
    std::string s(n, 0);
    in.seekg(std::streamoff(at));
    if (!in.read(s.data(), std::streamsize(n))) throw std::runtime_error("cannot read " + path);
    return s;
  };
  auto get = [&]<class T>(uint64_t at, T) { T t; __builtin_memcpy(&t, bytes(at, sizeof(T)).data(), sizeof(T)); return t; };

  auto eh = get(0, Elf64_Ehdr{});
  if (__builtin_memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_machine != EM_X86_64) throw std::runtime_error(path + " is not an x86-64 ELF file");
  Linked f;
  f.path = path;
  std::vector<Elf64_Phdr> load;
  std::string dynamic, interpreter;
  for (int i = 0; i < eh.e_phnum; i++) {
    auto p = get(eh.e_phoff + uint64_t(i) * eh.e_phentsize, Elf64_Phdr{});
    if (p.p_type == PT_LOAD) load.push_back(p);
    if (p.p_type == PT_LOAD && p.p_flags & PF_X) f.code += p.p_filesz;
    if (p.p_type == PT_DYNAMIC) dynamic = bytes(p.p_offset, p.p_filesz);
    if (p.p_type == PT_INTERP) interpreter = bytes(p.p_offset, p.p_filesz).c_str();
  }
  uint64_t strings = 0, stringsSize = 0;
  auto entries = [&](auto&& use) {
    for (size_t at = 0; at + sizeof(Elf64_Dyn) <= dynamic.size(); at += sizeof(Elf64_Dyn)) {
      Elf64_Dyn d;
      __builtin_memcpy(&d, dynamic.data() + at, sizeof d);
      if (d.d_tag == DT_NULL) break;
      use(d);
    }
  };
  entries([&](const Elf64_Dyn& d) {
    if (d.d_tag == DT_STRTAB) strings = d.d_un.d_ptr;
    if (d.d_tag == DT_STRSZ) stringsSize = d.d_un.d_val;
  });
  std::string text;
  for (auto& p : load) if (strings >= p.p_vaddr && strings - p.p_vaddr < p.p_filesz) text = bytes(p.p_offset + (strings - p.p_vaddr), std::min<uint64_t>(stringsSize, p.p_filesz - (strings - p.p_vaddr)));
  std::string rpath, runpath;
  entries([&](const Elf64_Dyn& d) {
    std::string s = d.d_un.d_val < text.size() ? std::string(text.c_str() + d.d_un.d_val) : "";
    if (d.d_tag == DT_NEEDED) f.needed.push_back(s);
    if (d.d_tag == DT_SONAME) f.name = s;
    if (d.d_tag == DT_RPATH) rpath = s;
    if (d.d_tag == DT_RUNPATH) runpath = s;
  });
  if (!interpreter.empty()) f.needed.push_back(interpreter);
  std::istringstream list(runpath.empty() ? rpath : runpath);
  const std::string here = fs::path(path).parent_path().string();
  for (std::string dir; std::getline(list, dir, ':');) {
    for (const char* origin : {"$ORIGIN", "${ORIGIN}"})
      for (size_t at; (at = dir.find(origin)) != std::string::npos;) dir.replace(at, __builtin_strlen(origin), here);
    if (!dir.empty()) f.searched.push_back(dir);
  }
  return f;
}

// The files of all programs. Each entry of `needs` lists what one file needs,
// directly or not, in the order the system loader searches them.
struct Files {
  std::vector<Linked> all;
  std::vector<std::vector<size_t>> needs;
  std::vector<size_t> order;  // each after those it needs, as far as there is no circle
};

Files collect(const std::vector<std::string>& programs, const std::string& root) {
  Files files;
  std::map<std::string, size_t> byPath, byName;
  auto add = [&](const std::string& path) {
    const std::string real = fs::canonical(path).string();
    auto [it, fresh] = byPath.try_emplace(real, files.all.size());
    if (!fresh) return it->second;
    files.all.push_back(readLinked(real));
    auto& f = files.all.back();
    // Its libraries lie next to the place the program was started from.
    byName.try_emplace(f.name.empty() ? fs::path(path).filename().string() : f.name, it->second);
    return it->second;
  };
  for (auto& p : programs) add(p);
  std::vector<std::vector<size_t>> direct;
  std::map<size_t, std::string> missing;
  for (size_t i = 0; i < files.all.size(); i++) {
    std::vector<size_t> to;
    for (const std::string& name : std::vector<std::string>(files.all[i].needed)) {
      if (auto known = byName.find(name); known != byName.end()) { to.push_back(known->second); continue; }
      std::vector<std::string> places;
      if (name.find('/') != std::string::npos) places = {root + name, name};
      else {
        // A path of the file itself, then those of the programs that load it, then the system.
        for (auto& dir : files.all[i].searched) places.insert(places.end(), {root + dir + "/" + name, dir + "/" + name});
        for (size_t p = 0; p < programs.size(); p++) for (auto& dir : files.all[p].searched) places.insert(places.end(), {root + dir + "/" + name, dir + "/" + name});
        for (const char* dir : {"/lib/x86_64-linux-gnu/", "/usr/lib/x86_64-linux-gnu/", "/lib64/", "/usr/lib64/", "/lib/", "/usr/lib/"}) places.push_back(root + dir + name);
      }
      std::error_code no;
      auto at = std::find_if(places.begin(), places.end(), [&](auto& p) { return fs::is_regular_file(p, no); });
      if (at == places.end()) { missing.try_emplace(i, name); continue; }
      size_t n = add(*at);
      byName.try_emplace(name, n);
      to.push_back(n);
    }
    direct.push_back(std::move(to));
  }
  for (size_t i = 0; i < files.all.size(); i++) {
    std::vector<size_t> found{i};
    for (size_t k = 0; k < found.size(); k++)
      for (size_t n : direct[found[k]]) if (std::find(found.begin(), found.end(), n) == found.end()) found.push_back(n);
    found.erase(found.begin());
    files.needs.push_back(std::move(found));
    files.order.push_back(i);
  }
  // What the first program cannot do without has to be there. A game may bring other libraries that
  // it never opens on this system.
  for (auto& [i, name] : missing) {
    const std::string what = files.all[i].path + " needs " + name + ", which is not there";
    if (i == 0 || std::find(files.needs[0].begin(), files.needs[0].end(), i) != files.needs[0].end()) throw std::runtime_error(what);
    fprintf(stderr, "%s\n", what.c_str());
  }
  std::stable_sort(files.order.begin(), files.order.end(), [&](size_t a, size_t b) { return files.needs[a].size() < files.needs[b].size(); });
  return files;
}

// ---- one file

std::string hex(uint64_t v) {
  char s[17];
  snprintf(s, sizeof s, "%016llx", static_cast<unsigned long long>(v));
  return s;
}

uint64_t hashOfFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::vector<uint8_t> all{std::istreambuf_iterator<char>(in), {}};
  if (!in) throw std::runtime_error("cannot read " + path);
  return monarch_file_hash(all.data(), all.size());
}

void link(const std::string& parts, const std::string& builtins, const std::string& to) {
  std::vector<std::string> names;
  for (auto& e : fs::directory_iterator(parts)) if (e.path().extension() == ".o") names.push_back(e.path().string());
  std::sort(names.begin(), names.end());
  std::vector<const char*> args{"ld.lld", "-shared", "-m", "aarch64linux", "--eh-frame-hdr", "-z", "max-page-size=16384", "--strip-debug", "-o", to.c_str()};
  for (auto& n : names) args.push_back(n.c_str());
  if (!builtins.empty()) args.push_back(builtins.c_str());
  // The linker makes its threads once and gives each a list, but counts the processors anew for every
  // file. Android takes some away at any time. Then the last threads would write behind the lists.
  static const std::string threads = "--threads=" + std::to_string(std::clamp(std::thread::hardware_concurrency(), 1u, 16u));
  args.push_back(threads.c_str());
  std::string said;
  llvm::raw_string_ostream out(said);
  if (lld::lldMain(args, out, out, {{lld::Gnu, &lld::elf::link}}).retCode) throw std::runtime_error("cannot link " + to + ": " + said);
}

void writeFile(const std::string& path, const std::string& text) {
  std::ofstream out(path + ".new", std::ios::binary);
  if (!(out << text).flush()) throw std::runtime_error("cannot write " + path);
  out.close();
  fs::rename(path + ".new", path);
}

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

// Another compiler makes other code, so what an older one left is of no use. android/translator.sh
// gives the hash of the sources that decide about the code: other changes cost no translation.
std::string compilerVersion() {
#ifdef MONARCH_TRANSLATION
  return MONARCH_TRANSLATION;
#else
  Dl_info self{};
  std::error_code no;
  const bool known = dladdr(reinterpret_cast<void*>(&compilerVersion), &self) && self.dli_fname && fs::exists(self.dli_fname, no);
  return hex(hashOfFile(known ? self.dli_fname : "/proc/self/exe"));
#endif
}

}  // namespace

std::vector<std::string> filesOf(const std::vector<std::string>& programs, const std::string& root) {
  std::vector<std::string> out;
  Files files = collect(programs, root);
  for (size_t i : files.order) out.push_back(files.all[i].path);
  return out;
}

void installPiece(const std::string& file, uint64_t address, const InstallOptions& o) {
  const std::string target = o.modules + "/" + hex(hashOfFile(file)), library = target + ".more-" + hex(address) + ".so", parts = target + ".more.parts";
  fs::remove_all(parts);
  BuildOptions b = o.build;
  b.program = true;
  b.check = b.lift.lines = false;
  b.outputDir = parts;
  if (fs::exists(target + ".misaligned")) readMisaligned(target + ".misaligned", b.lift);
  parallel(1, 1, [&](size_t) { translatePiece(ElfImage(file), b, address, target + ".draft/analysis"); });  // for its large stack
  link(parts, o.builtins, library + ".new");
  fs::rename(library + ".new", library);
  fs::remove_all(parts);
}

InstallReport install(const std::vector<std::string>& programs, const InstallOptions& o) {
  const auto began = std::chrono::steady_clock::now();
  InstallReport report;
  Files files = collect(programs, o.root);
  fs::create_directories(o.modules);
  const std::string version = compilerVersion(), stamp = o.modules + "/compiler";
  if (readFile(stamp) != version) {
    for (auto& e : fs::directory_iterator(o.modules)) if (e.path().extension() == ".so" || e.path().extension() == ".parts" || e.path().extension() == ".draft" || e.path().extension() == ".again") fs::remove_all(e.path());
    writeFile(stamp, version);
  }

  // <hash>.so       the file for the phone
  // <hash>.draft/   what a better version of it can be made from, if it is a draft
  // <hash>.counts   what the draft did while the program ran
  // <hash>.again    functions that are being translated again because of that
  // <hash>.hot      functions that LLVM has translated, or will if all is made anew
  std::vector<std::string> targets(files.all.size());
  std::vector<std::vector<uint64_t>> again(files.all.size());
  uint64_t total = 0, done = 0;  // in bytes of x86 code
  constexpr uint64_t kAgain = 5000;  // a function translated again takes as long as so many bytes in a draft
  for (size_t i : files.order) {
    const std::string hash = hex(hashOfFile(files.all[i].path)), &target = targets[i] = o.modules + "/" + hash;
    if (!o.ready.empty() && !fs::exists(target + ".so") && fs::exists(o.ready + "/" + hash + ".so"))
      for (const char* kind : {".contracts", ".so"}) {
        fs::remove(target + kind);  // a link to a file that is gone
        fs::create_symlink(fs::absolute(o.ready + "/" + hash + kind), target + kind);
      }
    if (o.build.draft && (fs::exists(target + ".draft") || !fs::exists(target + ".so"))) {
      again[i] = fs::exists(target + ".again") ? readList(target + ".again") : busyFunctions(target + ".counts");
      if (!again[i].empty()) writeFile(target + ".again", listOf(again[i]));
    }
    total += fs::exists(target + ".so") ? kAgain * again[i].size() : files.all[i].code;
  }
  for (size_t i : files.order) {
    const Linked& f = files.all[i];
    const std::string &target = targets[i], library = target + ".so", parts = target + ".parts", kept = target + ".draft", name = fs::path(f.path).filename().string();
    report.files++;
    const bool exists = fs::exists(library);
    if (exists && again[i].empty()) continue;
    const uint64_t work = exists ? kAgain * again[i].size() : f.code;
    auto tell = [&](double part) { if (o.progress) o.progress(name, (double(done) + part * double(work)) / double(total)); };
    tell(0);
    BuildOptions b = o.build;
    b.program = true;
    b.resume = true;
    b.check = b.lift.lines = false;  // for developers only
    b.progress = [&](double part) { tell(0.97 * part); };
    std::string key;  // what the objects depend on besides the file and the compiler
    if (fs::exists(target + ".misaligned")) {
      readMisaligned(target + ".misaligned", b.lift);
      key = readFile(target + ".misaligned");
    }
    std::vector<uint64_t> hot;
    if (b.draft) {
      hot = readList(target + ".hot");
      const std::set<uint64_t> known(hot.begin(), hot.end());
      for (uint64_t a : again[i]) if (!known.count(a)) hot.push_back(a);
    }
    if (exists) {
      b.outputDir = kept;
      const std::string list = listOf(again[i]);
      refine(ElfImage(f.path), b, again[i], "again-" + hex(monarch_file_hash(list.data(), list.size())));
      link(kept, o.builtins, library + ".new");
      report.refined += again[i].size();
    } else {
      b.hot.insert(hot.begin(), hot.end());
      key += listOf(hot);
      for (size_t n : files.needs[i]) if (fs::exists(targets[n] + ".contracts")) {
        b.needs.push_back(targets[n] + ".contracts");
        key += readFile(b.needs.back());
      }
      key = hex(monarch_file_hash(key.data(), key.size()));
      if (fs::exists(kept)) fs::rename(kept, parts);  // it was complete, only the library was not
      if (readFile(parts + "/key") != key) {
        fs::remove_all(parts);
        fs::create_directory(parts);
        writeFile(parts + "/key", key);
      }
      b.outputDir = parts;
      report.instructions += build(ElfImage(f.path), b).stats.instructions;
      link(parts, o.builtins, library + ".new");
      fs::rename(parts + "/contracts.txt", target + ".contracts");
      if (b.draft) fs::rename(parts, kept);
      report.built++;
    }
    fs::rename(library + ".new", library);
    if (!hot.empty()) writeFile(target + ".hot", listOf(hot));
    for (const char* used : {".counts", ".again"}) fs::remove(target + used);
    fs::remove_all(parts);
    done += work;
    tell(0);
  }
  report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
  return report;
}

}  // namespace monarch
