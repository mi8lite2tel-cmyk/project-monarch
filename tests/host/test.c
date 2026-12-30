// Runs under monarch-host with the limits of an Android app, linked with glibc.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/ptrace.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <elf.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_bad;
#define CHECK(x) do { errno = 0; if (!(x)) printf("FAILED line %d: %s (%s)\n", __LINE__, #x, strerror(errno)), ++g_bad; } while (0)
extern char** environ;

static const char* linkOf(const char* path) {
  static char text[4096];
  const ssize_t n = readlink(path, text, sizeof text - 1);
  text[n < 0 ? 0 : n] = 0;
  return text;
}
static int has(const char* path, const char* text) {
  char data[4096];
  const int f = open(path, O_RDONLY);
  const ssize_t n = f < 0 ? -1 : read(f, data, sizeof data - 1);
  if (f >= 0) close(f);
  if (n < 0) return 0;
  data[n] = 0;
  return !strcmp(data, text);
}
static int put(const char* path, const char* text, int mode) {
  const int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (f < 0) return 0;
  const int good = write(f, text, strlen(text)) == (ssize_t)strlen(text);
  close(f);
  return good;
}

static void paths(void) {
  char cwd[4096], real[4096];
  CHECK(!chdir("/") && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/"));
  CHECK(!mkdir("/tmp/a", 0755) && put("/tmp/a/file", "hello", 0644) && has("/tmp/a/file", "hello"));
  CHECK(!chdir("/tmp/a") && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/tmp/a"));
  CHECK(has("file", "hello") && has("../a/file", "hello") && has("/../../tmp/../../tmp/a/file", "hello") && has("//tmp//a/./file", "hello"));
  // A link to an absolute name, seen by the program as it made it and followed by the kernel.
  CHECK(!symlink("/tmp/a", "/tmp/link") && !strcmp(linkOf("/tmp/link"), "/tmp/a") && has("/tmp/link/file", "hello"));
  CHECK(!symlink("a/file", "/tmp/short") && !strcmp(linkOf("/tmp/short"), "a/file") && has("/tmp/short", "hello"));
  CHECK(!symlink("/proc/self/status", "/tmp/status") && !access("/tmp/status", R_OK) && !strcmp(linkOf("/tmp/status"), "/proc/self/status"));
  CHECK(realpath("/tmp/link/file", real) && !strcmp(real, "/tmp/a/file"));
  const int f = open("/tmp/a/file", O_RDONLY);
  char name[64];
  sprintf(name, "/proc/self/fd/%d", f);
  CHECK(!strcmp(linkOf(name), "/tmp/a/file"));
  close(f);
  CHECK(!strcmp(linkOf("/proc/self/cwd"), "/tmp/a"));
  CHECK(!rename("/tmp/a/file", "/tmp/a/other") && access("/tmp/a/file", F_OK) == -1 && errno == ENOENT);
  CHECK(!link("/tmp/a/other", "/tmp/a/second") && has("/tmp/a/second", "hello"));
  CHECK(link("/tmp/a/other", "/tmp/a/second") == -1 && errno == EEXIST);
  CHECK(!unlink("/tmp/a/other") && !rename("/tmp/a/second", "/tmp/a/other") && !truncate("/tmp/a/other", 2) && has("/tmp/a/other", "he"));
  struct stat s;
  CHECK(!stat("/tmp/a/other", &s) && s.st_size == 2 && !lstat("/tmp/link", &s) && S_ISLNK(s.st_mode));
  struct statx x;
  CHECK(!statx(AT_FDCWD, "/tmp/a/other", 0, STATX_SIZE, &x) && x.stx_size == 2);
  CHECK(open("/nowhere/x", O_RDONLY) == -1 && errno == ENOENT);
  CHECK(access("/data", F_OK) == -1);  // the folder of the app does not show
  char longName[5000];
  memset(longName, 'x', sizeof longName - 1);
  longName[0] = '/'; longName[sizeof longName - 1] = 0;
  CHECK(open(longName, O_RDONLY) == -1 && errno == ENAMETOOLONG);
  DIR* d = opendir("/tmp/a");
  int entries = 0;
  while (d && readdir(d)) ++entries;
  CHECK(entries == 3);
  if (d) closedir(d);
  CHECK(open("/dev/null", O_RDWR) >= 0 && open("/dev/urandom", O_RDONLY) >= 0);
  const int m = shm_open("/monarch", O_RDWR | O_CREAT, 0600);
  CHECK(m >= 0 && !ftruncate(m, 4096) && mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0) != MAP_FAILED && !access("/dev/shm/monarch", F_OK));
  CHECK(!shm_unlink("/monarch"));
  struct statfs file;
  CHECK(!statfs("/dev/shm/", &file) && file.f_type == 0x01021994);  // what glibc asks for
}

static void sockets(const char* path) {
  const int server = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  strcpy(a.sun_path, path);
  CHECK(!bind(server, (struct sockaddr*)&a, sizeof a) && !listen(server, 1));
  struct stat s;
  CHECK(!stat(path, &s) && S_ISSOCK(s.st_mode));
  CHECK(!connect(client, (struct sockaddr*)&a, sizeof a));
  const int other = syscall(SYS_accept, server, 0, 0);  // Android has only accept4
  char c = 0;
  CHECK(other >= 0 && write(client, "x", 1) == 1 && read(other, &c, 1) == 1 && c == 'x');
  close(other); close(client); close(server);
}

// Whether /proc/net/tcp shows the socket with that state (10: it listens) and those ports.
static int listed(const char* table, int socket, unsigned state, unsigned port, unsigned remote) {
  struct stat s;
  FILE* f = fopen(table, "r");
  if (!f || fstat(socket, &s)) return 0;
  char line[512];
  int found = 0;
  while (fgets(line, sizeof line, f)) {
    unsigned p, r, st, uid;
    unsigned long node;
    if (sscanf(line, " %*d: %*[0-9A-F]:%x %*[0-9A-F]:%x %x %*x:%*x %*x:%*x %*x %u %*d %lu", &p, &r, &st, &uid, &node) == 5 && node == s.st_ino)
      found += st == state && p == port && r == remote && uid == getuid();
  }
  fclose(f);
  return found == 1;
}

static void connections(void) {
  CHECK(open("/proc/net/udp", O_RDONLY) == -1 && errno == EACCES);  // the test has hidden them
  for (int six = 0; six < 2; ++six) {
    const int family = six ? AF_INET6 : AF_INET;
    const char* table = six ? "/proc/net/tcp6" : "/proc/net/tcp";
    union { struct sockaddr any; struct sockaddr_in four; struct sockaddr_in6 six; } a = {0}, b;
    if (six) a.six = (struct sockaddr_in6){.sin6_family = AF_INET6, .sin6_addr = in6addr_loopback};
    else a.four = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = six ? sizeof a.six : sizeof a.four;
    const int server = socket(family, SOCK_STREAM, 0), client = socket(family, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(!bind(server, &a.any, size) && !listen(server, 1) && !getsockname(server, &a.any, &size));
    CHECK(!connect(client, &a.any, size) || errno == EINPROGRESS);
    const int other = accept(server, 0, 0);
    CHECK(other >= 0 && !getsockname(client, &b.any, &size));
    const unsigned port = ntohs(a.four.sin_port), from = ntohs(b.four.sin_port);  // both families have it at one place
    CHECK(listed(table, server, 10, port, 0) && listed(table, client, 1, from, port) && listed(table, other, 1, port, from));
    char own[64];
    sprintf(own, "/proc/%d%s", getpid(), table + 5);
    CHECK(listed(own, client, 1, from, port) && !listed(six ? "/proc/net/tcp" : "/proc/net/tcp6", client, 1, from, port));
    CHECK(has(table, "") == 0 && access("/dev/shm/monarch-connections", F_OK) == 0);
    close(other); close(client); close(server);
  }
}

static volatile int g_signals;
static void onSignal(int s) {
  (void)s;
  char name[64];
  // A trapped call inside a signal handler, with every signal blocked.
  if (getcwd(name, sizeof name)) ++g_signals;
}
static void* thread(void* data) {
  for (int i = 0; i < 2000; ++i) {
    struct stat s;
    if (stat("/tmp/a", &s) || access("/tmp/none", F_OK) != -1) ++*(int*)data;
  }
  return 0;
}
static void signals(void) {
  struct sigaction a = {.sa_handler = onSignal}, old;
  sigfillset(&a.sa_mask);
  CHECK(!sigaction(SIGUSR1, &a, 0) && !raise(SIGUSR1) && g_signals == 1);
  sigset_t all, before, now;
  sigfillset(&all);
  CHECK(!sigprocmask(SIG_SETMASK, &all, &before) && !access("/tmp", F_OK) && !sigismember(&before, SIGUSR1));
  CHECK(!sigprocmask(SIG_SETMASK, 0, &now) && sigismember(&now, SIGUSR1));
  raise(SIGUSR1);
  CHECK(g_signals == 1);
  sigdelset(&all, SIGUSR1);
  CHECK(sigsuspend(&all) == -1 && errno == EINTR && g_signals == 2);
  raise(SIGUSR1);
  struct timespec t = {5, 0};
  CHECK(ppoll(0, 0, &t, &all) == -1 && errno == EINTR && g_signals == 3);
  raise(SIGUSR1);
  CHECK(pselect(0, 0, 0, 0, &t, &all) == -1 && errno == EINTR && g_signals == 4);
  sigprocmask(SIG_SETMASK, &before, 0);
  // SIGSYS belongs to the host, but the program gets back what it set.
  CHECK(!sigaction(SIGSYS, &a, &old) && old.sa_handler == SIG_DFL && !sigaction(SIGSYS, &old, &a) && a.sa_handler == onSignal);
  CHECK(!access("/tmp", F_OK));
  pthread_t threads[8];
  int bad = 0;
  for (int i = 0; i < 8; ++i) CHECK(!pthread_create(&threads[i], 0, thread, &bad));
  for (int i = 0; i < 20; ++i) kill(getpid(), SIGUSR1), usleep(5000);
  for (int i = 0; i < 8; ++i) pthread_join(threads[i], 0);
  CHECK(!bad && g_signals >= 5);
}

static int run(char* const* arguments, char* const* environment) {
  pid_t p;
  int status;
  fflush(stdout);
  if ((errno = posix_spawn(&p, arguments[0], 0, 0, arguments, environment))) return -errno;
  waitpid(p, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1000 - WTERMSIG(status);
}

static void programs(const char* self) {
  char* child[] = {(char*)"/usr/bin/test", (char*)"child", (char*)"two words", 0};
  char* environment[] = {(char*)"ONE=1", (char*)"TWO=2", 0};
  CHECK(!strcmp(linkOf("/proc/self/exe"), self));
  CHECK(run(child, environment) == 42);
  child[0] = (char*)"/proc/self/exe";
  CHECK(run(child, environment) == 42);
  child[0] = (char*)"/nowhere/program";
  CHECK(run(child, environment) == -ENOENT);
  CHECK(put("/tmp/a/noexec", "#!/bin/sh\n", 0644));
  child[0] = (char*)"/tmp/a/noexec";
  CHECK(run(child, environment) == -EACCES);
  CHECK(put("/tmp/a/script", "#! /usr/bin/test  script  option \nx", 0755));
  child[0] = (char*)"/tmp/a/script";
  CHECK(run(child, environment) == 43);
  CHECK(put("/tmp/a/shell", "#!/bin/sh\necho \"$0 $1\" > /tmp/a/said\nexit 7\n", 0755));
  child[0] = (char*)"/tmp/a/shell";
  CHECK(run(child, environ) == 7 && has("/tmp/a/said", "/tmp/a/shell child\n"));
  // The wrapper that Steam puts before a game is not needed, only what comes behind it.
  char* wrapped[] = {(char*)"/tmp/a/steam-launch-wrapper", (char*)"--no-scope", (char*)"--", (char*)"/usr/bin/test", (char*)"child", (char*)"two words", 0};
  CHECK(put(wrapped[0], "not a program", 0755));
  CHECK(run(wrapped, environment) == 42);
  CHECK(!chdir("/tmp/a"));
  child[0] = (char*)"./shell";
  CHECK(run(child, environ) == 7 && has("/tmp/a/said", "./shell child\n"));
  CHECK(system("/usr/bin/test child 'two words'; test $? = 44") == 0);
  FILE* f = popen("cat /tmp/a/other", "r");
  char text[8] = "";
  CHECK(f && fgets(text, sizeof text, f) && !strcmp(text, "he"));
  if (f) pclose(f);
  // Another process: its program and its command line show as on Linux.
  int in[2];
  CHECK(!pipe(in));
  const pid_t p = fork();
  if (p == 0) { dup2(in[0], 0); close(in[1]); execl("/bin/cat", "cat", (char*)0); _exit(1); }
  usleep(500000);
  char name[64], line[64];
  sprintf(name, "/proc/%d/exe", p);
  CHECK(!strcmp(linkOf(name), "/bin/cat") || !strcmp(linkOf(name), "/bin/busybox"));
  sprintf(name, "/proc/%d/cmdline", p);
  int fd = open(name, O_RDONLY);
  CHECK(read(fd, line, sizeof line) == 4 && !strcmp(line, "cat"));
  sprintf(name, "/proc/%d/comm", p);
  CHECK(has(name, "cat\n"));
  close(in[1]);
  waitpid(p, 0, 0);
}

// A program for x86-64 goes to the app; this thread is the app.
struct app { int server, answer; char texts[256]; size_t size; unsigned head[5]; };
static void* appOf(void* data) {
  struct app* a = data;
  const int c = accept(a->server, 0, 0);
  if (c < 0) return 0;
  if (recv(c, a->head, sizeof a->head, MSG_WAITALL) == sizeof a->head && a->head[4] <= sizeof a->texts) a->size = recv(c, a->texts, a->head[4], MSG_WAITALL);
  if (a->answer >= 0) CHECK(write(c, &a->answer, sizeof a->answer) == sizeof a->answer);
  close(c);
  return 0;
}
static void games(void) {
  Elf64_Ehdr header = {.e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, 1}, .e_type = ET_EXEC, .e_machine = EM_X86_64, .e_phentsize = sizeof(Elf64_Phdr)};
  const int f = open("/tmp/a/game", O_WRONLY | O_CREAT, 0755);
  CHECK(write(f, &header, sizeof header) == sizeof header);
  close(f);
  char* child[] = {(char*)"/tmp/a/game", (char*)"two words", (char*)"", 0};
  char* environment[] = {(char*)"ONE=1", 0};
  CHECK(run(child, environment) == 127);  // no app
  struct sockaddr_un at = {.sun_family = AF_UNIX, .sun_path = "/run/monarch-games"};
  struct app a = {.server = socket(AF_UNIX, SOCK_STREAM, 0)};
  CHECK(!bind(a.server, (struct sockaddr*)&at, sizeof at) && !listen(a.server, 4));
  static const char expected[] = "/tmp/a\0/tmp/a/game\0/tmp/a/game\0two words\0\0ONE=1";
  for (a.answer = 5; a.answer >= -1; a.answer -= 6) {  // an exit code, and an app that ends
    pthread_t t;
    a.size = 0;
    CHECK(!pthread_create(&t, 0, appOf, &a) && !chdir("/tmp/a"));
    CHECK(run(child, environment) == (a.answer < 0 ? 127 : 5));
    pthread_join(t, 0);
    CHECK(a.head[0] == 0x3147474d && a.head[2] == 3 && a.head[3] == 1 && a.size == sizeof expected && !memcmp(a.texts, expected, sizeof expected));
  }
  close(a.server);
}

static int change(int set, int number, int by, int flags) {
  struct sembuf o = {number, by, flags};
  return semop(set, &o, 1);
}
static void semaphores(void) {
  const int set = semget(0x1234, 2, IPC_CREAT | IPC_EXCL | 0600);
  CHECK(set >= 0 && semget(0x1234, 2, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST && semget(0x1234, 0, 0) == set);
  CHECK(semget(0x9999, 1, 0) == -1 && errno == ENOENT);
  CHECK(!semctl(set, 0, SETVAL, 1) && semctl(set, 0, GETVAL) == 1 && !change(set, 0, -1, 0) && change(set, 0, -1, IPC_NOWAIT) == -1 && errno == EAGAIN);
  // Ping-pong between two processes.
  pid_t p = fork();
  if (p == 0) {
    for (int i = 0; i < 500; ++i) if (change(set, 0, -1, 0) || change(set, 1, 1, 0)) _exit(1);
    _exit(0);
  }
  int bad = 0, status;
  for (int i = 0; i < 500; ++i) bad += change(set, 0, 1, 0) || change(set, 1, -1, 0);
  CHECK(!bad && waitpid(p, &status, 0) == p && status == 0);
  // A counter under a semaphore that several processes and threads want.
  int* counter = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(!change(set, 0, 1, 0));
  for (int n = 0; n < 4; ++n)
    if (fork() == 0) {
      for (int i = 0; i < 300; ++i) { change(set, 0, -1, SEM_UNDO); ++*(volatile int*)counter; change(set, 0, 1, SEM_UNDO); }
      _exit(0);
    }
  while (wait(0) > 0) {}
  CHECK(*counter == 1200);
  // Who is killed gives back what it had.
  p = fork();
  if (p == 0) { change(set, 0, -1, SEM_UNDO); change(set, 1, 1, 0); pause(); }
  CHECK(!change(set, 1, -1, 0) && semctl(set, 0, GETVAL) == 0 && !kill(p, SIGKILL) && waitpid(p, 0, 0) == p);
  CHECK(!change(set, 0, -1, 0));
  struct timespec t = {0, 50000000};
  struct sembuf down = {0, -1, 0};
  CHECK(semtimedop(set, &down, 1, &t) == -1 && errno == EAGAIN);
  p = fork();
  if (p == 0) _exit(change(set, 0, -1, 0) == -1 && errno == EIDRM ? 0 : 1);
  while (semctl(set, 0, GETNCNT) != 1) usleep(1000);
  CHECK(!semctl(set, 0, IPC_RMID) && waitpid(p, &status, 0) == p && status == 0 && semctl(set, 0, GETVAL) == -1 && errno == EINVAL);
  // glibc gives a named semaphore its name with link() while it has it in memory.
  sem_t *one = sem_open("/monarch", O_CREAT | O_EXCL, 0600, 0), *two;
  CHECK(one != SEM_FAILED);
  p = fork();
  if (p == 0) _exit((two = sem_open("/monarch", 0)) == SEM_FAILED || sem_post(two));
  CHECK(waitpid(p, &status, 0) == p && status == 0 && sem_trywait(one) == 0 && !sem_unlink("/monarch"));
}

static void memory(void) {
  const int id = shmget(0x4321, 10000, IPC_CREAT | IPC_EXCL | 0600), other = shmget(IPC_PRIVATE, 5, 0600);
  CHECK(id >= 0 && other >= 0 && other != id && shmget(0x4321, 10000, 0) == id && shmget(0x4321, 20000, 0) == -1 && errno == EINVAL);
  char *a = shmat(id, 0, 0), *b = shmat(id, 0, SHM_RDONLY);
  CHECK(a != (char*)-1 && b != (char*)-1 && a != b && !a[9999]);
  const pid_t p = fork();
  if (p == 0) { char* c = shmat(id, 0, 0); strcpy(c + 5000, "child"); _exit(0); }
  waitpid(p, 0, 0);
  CHECK(!strcmp(b + 5000, "child"));
  struct shmid_ds info;
  CHECK(!shmctl(id, IPC_STAT, &info) && info.shm_segsz == 10000 && !shmctl(id, IPC_RMID, 0) && !strcmp(a + 5000, "child"));
  CHECK(!shmdt(a) && !shmdt(b) && shmdt(b) == -1 && errno == EINVAL && shmat(id, 0, 0) == (void*)-1 && !shmctl(other, IPC_RMID, 0));
}

static void forbidden(void) {
  CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == -1 && errno == EPERM);
  CHECK(syscall(SYS_mq_unlink, "x") == -1 && errno == ENOSYS);
  CHECK(setuid(getuid()) == 0 && setuid(0) == -1 && errno == EPERM);
  void* head = 0;
  size_t size = 0;
  CHECK(!syscall(SYS_get_robust_list, 0, &head, &size) && head && size == 24);
}

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "child")) {
    if (getenv("MONARCH_HOST")) return 1;
    if (!environ[0]) return 2;
    if (argc != 3 || strcmp(argv[2], "two words")) return 3;
    return getenv("ONE") && getenv("TWO") && !strcmp(getenv("TWO"), "2") && !environ[2] ? 42 : 44;
  }
  if (argc > 1 && !strcmp(argv[1], "script  option")) return argc == 5 && !strcmp(argv[2], "/tmp/a/script") && !strcmp(argv[3], "child") ? 43 : 1;
  printf("uid %d, argument %s\n", getuid(), argc > 1 ? argv[1] : "none");
  paths();
  sockets("/tmp/socket");
  // With the folder of the app in front, this name has no room in an address.
  char longPath[108] = "/tmp/";
  memset(longPath + 5, 'y', 85);
  CHECK(!mkdir(longPath, 0755));
  strcat(longPath, "/socket");
  sockets(longPath);
  connections();
  signals();
  programs("/usr/bin/test");
  games();
  semaphores();
  memory();
  forbidden();
  printf(g_bad ? "%d checks failed\n" : "all checks passed\n", g_bad);
  return g_bad != 0;
}
