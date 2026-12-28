// C++ exceptions. The program brings its own C++ library, recompiled like the
// rest; only the walk over the stack is done here, on the ARM stack.
//
// Every ARM frame with a handler names its x86 call site (MonarchCallSite). For
// it the original personality routine of the program is asked, with a made-up
// _Unwind_Context. So the rules of the language stay those of the program.
#include <unwind.h>

#include <cstdlib>
#include <cstring>

#include "internal.h"

using namespace monarch_runtime;

namespace {

// Start of the exception object of the program, the same on every x86-64 system.
struct GuestException {
  uint64_t cls, cleanup, private1, private2;
};

struct HostException {
  _Unwind_Exception base;
  GuestException* guest;
  GuestState* state;
  uint64_t stop, stopArgument;  // forced unwinding: thread exit and cancellation
};

// What the personality routine of the program sees as _Unwind_Context.
struct GuestContext {
  uint64_t ip, table, function, cfa, reg[2];
};

constexpr uint64_t kClass = 0x4d4f4e4152434800;  // "MONARCH"

HostException* hostOf(GuestException* g) { return reinterpret_cast<HostException*>(g->private2); }

void release(HostException* e) {
  if (!e) return;
  e->guest->private2 = 0;
  free(e);
}

HostException* wrap(GuestState* s) {
  auto* g = reinterpret_cast<GuestException*>(s->gpr[G_RDI]);
  void* memory = nullptr;
  if (posix_memalign(&memory, alignof(HostException), sizeof(HostException))) fail("out of memory for an exception", s->rip);
  auto* e = new (memory) HostException{};
  e->base.exception_class = kClass;
  e->guest = g;
  e->state = s;
  g->private2 = reinterpret_cast<uint64_t>(e);
  return e;
}

// ---- the table LLVM wrote for an ARM function

struct Reader {
  const uint8_t* at;
  uint64_t uleb() {
    uint64_t v = 0;
    int shift = 0;
    uint8_t c;
    do { c = *at++; v |= uint64_t(c & 127) << shift; shift += 7; } while (c & 128);
    return v;
  }
  template <class T> uint64_t fixed() { T v; memcpy(&v, at, sizeof v); at += sizeof v; return uint64_t(int64_t(v)); }
  uint64_t pointer(uint8_t encoding) {
    auto from = reinterpret_cast<uint64_t>(at);
    uint64_t v = 0;
    switch (encoding & 15) {
      case 0: case 4: case 12: v = fixed<int64_t>(); break;
      case 1: v = uleb(); break;
      case 2: v = fixed<uint16_t>(); break;
      case 3: v = fixed<uint32_t>(); break;
      case 10: v = fixed<int16_t>(); break;
      case 11: v = fixed<int32_t>(); break;
      default: abort();
    }
    if (v && (encoding & 0x70) == 0x10) v += from;
    if (v && encoding & 0x80) memcpy(&v, reinterpret_cast<void*>(v), 8);
    return v;
  }
};

struct Landing { uint64_t pad = 0; const MonarchCallSite* site = nullptr; };

Landing findLanding(_Unwind_Context* c) {
  auto* table = static_cast<const uint8_t*>(reinterpret_cast<const void*>(_Unwind_GetLanguageSpecificData(c)));
  if (!table) return {};
  int before = 0;
  uint64_t ip = _Unwind_GetIPInfo(c, &before);
  if (!before) ip--;
  uint64_t function = _Unwind_GetRegionStart(c), pads = function;
  Reader r{table};
  uint8_t encoding = *r.at++;
  if (encoding != 0xff) pads = r.pointer(encoding);
  uint8_t typeEncoding = *r.at++;
  const uint8_t* types = nullptr;
  if (typeEncoding != 0xff) { uint64_t n = r.uleb(); types = r.at + n; }
  encoding = *r.at++;
  uint64_t length = r.uleb();
  const uint8_t* actions = r.at + length;
  while (r.at < actions) {
    uint64_t start = r.pointer(encoding), size = r.pointer(encoding), pad = r.pointer(encoding), action = r.uleb();
    if (ip < function + start || ip >= function + start + size) continue;
    if (pad && !action) return {pads + pad, nullptr};  // no handler, only something to put back
    if (!pad || !types) return {};
    // monarchc gives every other landing pad exactly one clause: its call site.
    Reader a{actions + action - 1};
    uint64_t type = a.uleb();  // a positive number below 64 looks the same signed and unsigned
    int width = (typeEncoding & 15) == 4 || (typeEncoding & 15) == 12 || (typeEncoding & 15) == 0 ? 8 : 4;
    if (type >= 64) type = a.at[-1] & 64 ? 0 : type;
    Reader t{types - type * width};
    return {pads + pad, reinterpret_cast<const MonarchCallSite*>(t.pointer(typeEncoding))};
  }
  return {};
}

uint64_t arg(GuestState* s, int i) {
  static const int order[6] = {G_RDI, G_RSI, G_RDX, G_RCX, 8, 9};
  return s->gpr[order[i]];
}
GuestContext* contextArg(GuestState* s) { return reinterpret_cast<GuestContext*>(arg(s, 0)); }

_Unwind_Reason_Code onForced(int, _Unwind_Action actions, _Unwind_Exception_Class, _Unwind_Exception* x, _Unwind_Context*, void*) {
  if (!(actions & _UA_END_OF_STACK)) return _URC_NO_REASON;
  // All cleanups have run. The stop function of the program now leaves with
  // longjmp to the start of the thread.
  auto* e = reinterpret_cast<HostException*>(x);
  GuestContext context{};
  uint64_t args[6] = {1, uint64_t(actions), e->guest->cls, uint64_t(e->guest), uint64_t(&context), e->stopArgument};
  monarch_call(e->state, e->stop, 6, args);
  return _URC_NO_REASON;
}

}  // namespace

extern "C" {

_Unwind_Reason_Code monarch_personality(int, _Unwind_Action actions, _Unwind_Exception_Class cls, _Unwind_Exception* x, _Unwind_Context* c) {
  auto on = findLanding(c);
  if (on.pad && !on.site && !(actions & _UA_SEARCH_PHASE)) {
    _Unwind_SetGR(c, __builtin_eh_return_data_regno(0), reinterpret_cast<uint64_t>(x));
    _Unwind_SetIP(c, on.pad);
    return _URC_INSTALL_CONTEXT;
  }
  if (!on.site || cls != kClass) return _URC_CONTINUE_UNWIND;
  auto* e = reinterpret_cast<HostException*>(x);
  auto* site = on.site;
  auto* module = reinterpret_cast<const MonarchModule*>(reinterpret_cast<const char*>(site) + site->module);
  uint64_t base = module->base;
  uint64_t personality = base + (site->personality & 0x7fffffff);
  if (site->personality >> 31) memcpy(&personality, reinterpret_cast<void*>(personality), 8);
  GuestContext g{base + site->return_address, base + site->table, base + site->function, 0, {}};
  uint64_t args[5] = {1, uint64_t(actions), e->guest->cls, uint64_t(e->guest), uint64_t(&g)};
  auto answer = _Unwind_Reason_Code(uint32_t(monarch_call(e->state, personality, 5, args)));
  if (answer != _URC_INSTALL_CONTEXT) return answer;
  _Unwind_SetGR(c, __builtin_eh_return_data_regno(0), g.reg[0]);
  _Unwind_SetGR(c, __builtin_eh_return_data_regno(1), g.reg[1]);
  _Unwind_SetIP(c, on.pad);
  if (actions & _UA_HANDLER_FRAME) release(e);  // caught: the unwinder does not look at it again
  return _URC_INSTALL_CONTEXT;
}

void monarch_unwind_on(void* x) { _Unwind_Resume(static_cast<_Unwind_Exception*>(x)); __builtin_unreachable(); }

void monarch_lib_Unwind_RaiseException(GuestState* s) {
  auto* e = wrap(s);
  e->guest->private1 = 0;
  uint32_t failed = _Unwind_RaiseException(&e->base);  // returns only when nobody handles it
  release(e);
  s->gpr[G_RAX] = failed;
}

void monarch_lib_Unwind_ForcedUnwind(GuestState* s) {
  auto* e = wrap(s);
  e->stop = e->guest->private1 = arg(s, 1);
  e->stopArgument = arg(s, 2);
  s->gpr[G_RAX] = uint32_t(_Unwind_ForcedUnwind(&e->base, onForced, nullptr));
}

void monarch_lib_Unwind_Resume(GuestState* s) {
  auto* e = hostOf(reinterpret_cast<GuestException*>(arg(s, 0)));
  e->state = s;
  _Unwind_Resume(&e->base);
}

void monarch_lib_Unwind_Resume_or_Rethrow(GuestState* s) {
  auto* g = reinterpret_cast<GuestException*>(arg(s, 0));
  if (g->private1) return monarch_lib_Unwind_Resume(s);
  release(hostOf(g));
  monarch_lib_Unwind_RaiseException(s);
}

void monarch_lib_Unwind_DeleteException(GuestState* s) {
  auto* g = reinterpret_cast<GuestException*>(arg(s, 0));
  release(hostOf(g));
  uint64_t args[2] = {_URC_FOREIGN_EXCEPTION_CAUGHT, uint64_t(g)};
  if (g->cleanup) monarch_call(s, g->cleanup, 2, args);
}

// Frames without handlers do not know their x86 address, so there is nothing to report yet.
void monarch_lib_Unwind_Backtrace(GuestState* s) { s->gpr[G_RAX] = _URC_END_OF_STACK; }
void monarch_lib_Unwind_FindEnclosingFunction(GuestState* s) { s->gpr[G_RAX] = 0; }

void monarch_lib_Unwind_GetIP(GuestState* s) { s->gpr[G_RAX] = contextArg(s)->ip; }
void monarch_lib_Unwind_GetIPInfo(GuestState* s) {
  memset(reinterpret_cast<void*>(arg(s, 1)), 0, 4);
  s->gpr[G_RAX] = contextArg(s)->ip;
}
void monarch_lib_Unwind_SetIP(GuestState* s) { contextArg(s)->ip = arg(s, 1); }
void monarch_lib_Unwind_GetGR(GuestState* s) { s->gpr[G_RAX] = contextArg(s)->reg[arg(s, 1) & 1]; }
void monarch_lib_Unwind_SetGR(GuestState* s) { contextArg(s)->reg[arg(s, 1) & 1] = arg(s, 2); }
void monarch_lib_Unwind_GetCFA(GuestState* s) { s->gpr[G_RAX] = contextArg(s)->cfa; }
void monarch_lib_Unwind_GetLanguageSpecificData(GuestState* s) { s->gpr[G_RAX] = contextArg(s)->table; }
void monarch_lib_Unwind_GetRegionStart(GuestState* s) { s->gpr[G_RAX] = contextArg(s)->function; }
void monarch_lib_Unwind_GetDataRelBase(GuestState* s) { s->gpr[G_RAX] = 0; }
void monarch_lib_Unwind_GetTextRelBase(GuestState* s) { s->gpr[G_RAX] = 0; }

}  // extern "C"
