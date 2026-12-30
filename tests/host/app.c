// Stands in for Android: gives a program the rights of an app and the filter that every app gets.
#define _GNU_SOURCE
// Usage: app <uid> <allowed.txt> <program> [arguments]
#include <errno.h>
#include <grp.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char** argv) {
  if (argc < 4) return 2;
  static struct sock_filter code[1200];
  int n = 0;
  code[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
  // SELinux gives this answer to an app that makes a hard link.
  code[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_linkat, 0, 1);
  code[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES);
  FILE* f = fopen(argv[2], "r");
  int number;
  if (!f) return 2;
  while (fscanf(f, "%d %*s", &number) == 1) {
    code[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, number, 0, 1);
    code[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
  }
  fclose(f);
  code[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
  struct sock_fprog program = {n, code};
  const uid_t uid = atoi(argv[1]);
  const gid_t groups[] = {3003, uid};
  // Like Android's zygote: the filter first, while this process may still install it.
  if (setgroups(2, groups) || setresgid(uid, uid, uid) || prctl(PR_SET_KEEPCAPS, 1)) return perror("app"), 2;
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || setresuid(uid, uid, uid)) return perror("app"), 2;
  if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &program)) return perror("seccomp"), 2;
  execv(argv[3], argv + 3);
  perror(argv[3]);
  return 127;
}
