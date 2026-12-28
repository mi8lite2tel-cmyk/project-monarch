// QEMU plugin: counts the ARM64 instructions a program executes, by kind.
// Unlike time, the numbers do not depend on the machine QEMU runs on.
// With `out=FILE` it also writes every executed block: address, instructions, runs.
//   gcc -shared -fPIC -O2 -I <qemu source>/include/qemu $(pkg-config --cflags glib-2.0) count.c -o count.so
//   qemu-aarch64 -d plugin -plugin ./count.so,out=blocks.txt <program>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

enum { ALL, LOAD_STORE, LOAD_ACQUIRE, STORE_RELEASE, BARRIER, ATOMIC, BRANCH, KINDS };
static const char *const names[KINDS] = {"instructions", "loads and stores", "  ldapr, ldar", "  stlr", "  dmb", "  atomics", "branches"};

// Counted per block and summed at the end: threads that add to one number at the same time lose some.
typedef struct Block { uint64_t pc, runs; unsigned n[KINDS]; struct Block *next; } Block;
static Block *blocks;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static const char *out;

static void translate(qemu_plugin_id_t id, struct qemu_plugin_tb *tb) {
  (void)id;
  Block *b = calloc(1, sizeof *b);
  unsigned *n = b->n;
  n[ALL] = (unsigned)qemu_plugin_tb_n_insns(tb);
  for (unsigned i = 0; i < n[ALL]; i++) {
    uint32_t op;
    memcpy(&op, qemu_plugin_insn_data(qemu_plugin_tb_get_insn(tb, i)), 4);
    n[LOAD_STORE] += (op >> 25 & 5) == 4;
    n[LOAD_ACQUIRE] += (op & 0x3ffffc00) == 0x38bfc000 || (op & 0x3ffffc00) == 0x08dffc00;
    n[STORE_RELEASE] += (op & 0x3ffffc00) == 0x089ffc00;
    n[BARRIER] += (op & 0xfffff0ff) == 0xd50330bf;
    n[ATOMIC] += (op & 0x3f200c00) == 0x38200000 && (op & 0x3ffffc00) != 0x38bfc000;
    n[BRANCH] += (op >> 26 & 7) == 5;
  }
  b->pc = qemu_plugin_tb_vaddr(tb);
  pthread_mutex_lock(&lock);
  b->next = blocks;
  blocks = b;
  pthread_mutex_unlock(&lock);
  qemu_plugin_register_vcpu_tb_exec_inline(tb, QEMU_PLUGIN_INLINE_ADD_U64, &b->runs, 1);
}

static void finish(qemu_plugin_id_t id, void *p) {
  (void)id; (void)p;
  char line[80];
  uint64_t total[KINDS] = {0};
  for (Block *b = blocks; b; b = b->next) for (int k = 0; k < KINDS; k++) total[k] += b->runs * b->n[k];
  for (int k = 0; k < KINDS; k++) {
    snprintf(line, sizeof line, "%-18s %15" PRIu64 "  %5.1f%%\n", names[k], total[k], total[ALL] ? 100.0 * (double)total[k] / (double)total[ALL] : 0);
    qemu_plugin_outs(line);
  }
  FILE *f = out ? fopen(out, "w") : NULL;
  if (!f) return;
  for (Block *b = blocks; b; b = b->next) if (b->runs) fprintf(f, "%" PRIx64 " %u %" PRIu64 "\n", b->pc, b->n[ALL], b->runs);
  fclose(f);
  // Where everything was in memory, to find the functions behind the addresses.
  snprintf(line, sizeof line, "%.70s.maps", out);
  FILE *from = fopen("/proc/self/maps", "r"), *to = fopen(line, "w");
  for (int c; from && to && (c = getc(from)) != EOF;) putc(c, to);
  if (from) fclose(from);
  if (to) fclose(to);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
  (void)info;
  for (int i = 0; i < argc; i++) if (!strncmp(argv[i], "out=", 4)) out = strdup(argv[i] + 4);
  qemu_plugin_register_vcpu_tb_trans_cb(id, translate);
  qemu_plugin_register_atexit_cb(id, finish, NULL);
  return 0;
}
