// setjmp, signals, files, processes, printing.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include "watch.h"

static jmp_buf back;
static sigjmp_buf from_signal;
static volatile int hits;

__attribute__((noinline)) static void jump(int depth, int value) {
  volatile char room[64];
  room[0] = (char)depth;
  if (depth) { jump(depth - 1, value); room[1] = room[0]; } else longjmp(back, value);
}
static void on_usr1(int s, siginfo_t* i, void* c) { hits++; printf("signal %d, value %d, context %d\n", s, i->si_value.sival_int, c != NULL); }
static void on_segv(int s) { siglongjmp(from_signal, s); }
static void on_alarm(int s) { (void)s; hits += 100; }
static int compare(const void* a, const void* b) { return *(const int*)a - *(const int*)b; }

// A switch, and right after it a function pointer called as the last step. The
// second jump has nothing to do with the table of the first.
int step(int kind, int v, int (*last)(int));
__asm__(".text\n.type step, @function\nstep: .cfi_startproc\n cmp $2, %edi\n ja 4f\n mov %edi, %edi\n lea 5f(%rip), %rcx\n movslq (%rcx,%rdi,4), %rax\n add %rcx, %rax\n jmp *%rax\n"
        "1: add $7, %esi\n jmp 4f\n2: xor $21, %esi\n jmp 4f\n3: neg %esi\n4: mov %rdx, %rax\n mov %esi, %edi\n jmp *%rax\n.cfi_endproc\n.size step, . - step\n"
        ".section .rodata\n.align 4\n5: .long 1b - 5b, 2b - 5b, 3b - 5b\n.text");
// Two switches in a loop-like order: the table of the second one is chosen below
// it, and the register that is checked is not the one that indexes. The word
// after the table points into the middle of an instruction.
int route(int kind, int v);
__asm__(".text\n.type route, @function\nroute: .cfi_startproc\n cmp $2, %edi\n ja 8f\n mov %edi, %eax\n mov %edi, %edx\n lea 9f(%rip), %rcx\n movslq (%rcx,%rax,4), %rax\n add %rcx, %rax\n jmp *%rax\n"
        "1: cmp $2, %edi\n ja 8f\n movslq (%rcx,%rdx,4), %rax\n add %rcx, %rax\n jmp *%rax\n"
        "2: lea 10f(%rip), %rcx\n add $1, %esi\n jmp 1b\n3: lea 10f(%rip), %rcx\n sub $5, %esi\n jmp 1b\n"
        "4: mov $0x06060606, %eax\n add %esi, %eax\n ret\n5: lea (%rsi,%rsi), %eax\n ret\n6: neg %esi\n8: mov %esi, %eax\n ret\n.cfi_endproc\n.size route, . - route\n"
        ".section .rodata\n.align 4\n9: .long 2b - 9b, 3b - 9b, 2b - 9b\n10: .long 4b - 10b, 5b - 10b, 6b - 10b, 4b + 1 - 10b\n.text");
// Known by its address only: no symbol, no unwind entry, no direct call.
int hidden(int v) __asm__(".Lhidden");
__asm__(".text\n.Lhidden: lea 1(%rdi,%rdi,4), %eax\n ret");
static int twice(int v) { return 2 * v; }
static int thrice(int v) { return 3 * v; }

// Like the loader of PNG pictures in SuperTuxKart: its caller got wrong registers.
static void sets_place(void* p) {
  int* n = p;
  long left = use_registers(*n);
  if (setjmp(back)) { *n += 100; return; }
  if (*n & 1) longjmp(back, 1);
  *n += left != 0;
}

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "child")) { printf("child program says %s\n", getenv("GREETING")); return 9; }
  int a = 11, b = 22, c = 33, d = 44, e = 55;
  volatile int rounds = 0;
  int v = setjmp(back);
  if (rounds < 3) { rounds++; printf("setjmp gave %d\n", v); jump(rounds * 5, rounds * 10); }
  printf("after longjmp %d %d %d %d %d %d\n", a, b, c, d, e, rounds);
  if (setjmp(back) == 0) longjmp(back, 0); else puts("zero became one");
  for (int n = 1; n < 3; n++) { int x = n, changed = watch(sets_place, &x, 1000 * n); printf("setjmp below: %d, %d registers changed\n", x, changed); }

  for (int i = 0; i < 4; i++) printf("step %d: %d %d %d\n", i, step(i, 100, twice), step(i, 100, thrice), step(i, 100, hidden));
  for (int i = 0; i < 4; i++) printf("route %d: %d\n", i, route(i, 100));

  struct sigaction sa = {0};
  sa.sa_sigaction = on_usr1;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGUSR1, &sa, NULL);
  union sigval value = {.sival_int = 1234};
  sigqueue(getpid(), SIGUSR1, value);
  signal(SIGSEGV, on_segv);
  for (int i = 0; i < 3; i++) {
    int s = sigsetjmp(from_signal, 1);
    if (!s) { *(volatile int*)8 = 1; puts("not reached"); }
    printf("came back from signal %d\n", s);
  }
  sigset_t set, old;
  sigemptyset(&set); sigaddset(&set, SIGUSR1);
  sigprocmask(SIG_BLOCK, &set, &old);
  sigqueue(getpid(), SIGUSR1, value);
  printf("blocked: %d hits\n", hits);
  sigprocmask(SIG_SETMASK, &old, NULL);
  printf("released: %d hits\n", hits);
  signal(SIGALRM, on_alarm);
  alarm(1);
  pause();
  printf("after the alarm: %d hits, errno %d\n", hits, errno == EINTR);

  char dir[] = "/tmp/monarch-XXXXXX", path[64];
  if (!mkdtemp(dir)) return 1;
  snprintf(path, sizeof path, "%s/file", dir);
  FILE* f = fopen(path, "w+");
  fprintf(f, "%d %s %.17g %Lg\n", 5, "five", 1.0 / 3, 1.0L / 7);
  rewind(f);
  int n; char word[16]; double x; long double y;
  int got = fscanf(f, "%d %15s %lf %Lf", &n, word, &x, &y);
  printf("%d: %d %s %.17g %.18Lg\n", got, n, word, x, y);
  fclose(f);
  struct stat st;
  stat(path, &st);
  printf("size %ld mode %o links %ld regular %d\n", (long)st.st_size, st.st_mode & 0777 & ~022, (long)st.st_nlink, S_ISREG(st.st_mode));
  int denied = open(dir, O_WRONLY);
  printf("directory as file: %d %s\n", denied, strerror(errno));
  int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  printf("open directory %d, file as directory: %d\n", fd >= 0, open(path, O_RDONLY | O_DIRECTORY));
  char link[64], target[64] = {0};
  snprintf(link, sizeof link, "%s/link", dir);
  printf("link %d ", symlink("file", link));
  ssize_t length = readlink(link, target, 63);
  printf("%zd %s, nofollow %d\n", length, target, open(link, O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP);
  DIR* l = opendir(dir);
  int entries = 0;
  for (struct dirent* q; (q = readdir(l));) entries++;
  closedir(l);
  int m = open(path, O_RDWR);
  char* map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
  map[0] = '7';
  munmap(map, 4096);
  char first;
  ssize_t wrote = pread(m, &first, 1, 0);
  printf("entries %d, map wrote %zd %c\n", entries, wrote, first);
  unlink(path); unlink(link); rmdir(dir);

  int p[2];
  if (pipe(p)) return 1;
  int ep = epoll_create1(0);
  struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 0x1122334455667788}, out[4];
  epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
  printf("epoll empty %d ", epoll_wait(ep, out, 4, 10));
  if (write(p[1], "hi", 2) != 2) return 1;
  int ready = epoll_wait(ep, out, 4, 1000);
  printf("ready %d %llx ", ready, (unsigned long long)out[0].data.u64);
  struct pollfd pf = {p[0], POLLIN, 0};
  ready = poll(&pf, 1, 1000);
  printf("poll %d %d\n", ready, pf.revents);
  fflush(stdout);

  setenv("GREETING", "good day", 1);
  pid_t pid = fork();
  if (!pid) _exit(5);
  int status;
  waitpid(pid, &status, 0);
  printf("child ended with %d\n", WEXITSTATUS(status));
  FILE* sh = popen("echo from the shell; exit 4", "r");
  char line[64];
  printf("%s", fgets(line, sizeof line, sh));
  printf("shell ended with %d\n", WEXITSTATUS(pclose(sh)));

  int numbers[] = {5, 3, 9, -1, 7, 0, 12, 4};
  qsort(numbers, 8, sizeof(int), compare);
  for (int i = 0; i < 8; i++) printf("%d ", numbers[i]);
  int wanted = 9;
  printf("found at %ld\n", (long)((int*)bsearch(&wanted, numbers, 8, sizeof(int), compare) - numbers));
  printf("%e %a %.3f %g %Lf %'d|%-8s|%08x|%lc\n", 12345.678, 0.1, M_PI, 1e-300, 2.5L, 1234567, "left", 0xbeef, L'z');
  printf("sin %.17g exp %.17g pow %.17g atan2 %.17g\n", sin(1), exp(1), pow(2, 0.5), atan2(1, 2));
  time_t t = 1700000000;
  struct tm tm;
  gmtime_r(&t, &tm);
  strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S %A", &tm);
  char* rest;
  long parsed = strtol("0x7fzz", &rest, 16);
  printf("%s, locale %s, %ld %s\n", line, setlocale(LC_ALL, "C"), parsed, rest);
  char* big = malloc(50 << 20);
  memset(big, 'x', 50 << 20);
  memmove(big + 1, big, (50 << 20) - 1);
  big[(50 << 20) - 1] = 0;
  printf("%zu\n", strlen(big));
  free(big);
  puts("end");
  fflush(stdout);
  abort();
}
