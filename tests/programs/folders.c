// Everything a game does with its settings and saves. The recompiled game means folders of Steam, which
// are elsewhere on a phone (MONARCH_STEAM). Usage: folders <path of the home folder>
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <utime.h>

static char room[4][PATH_MAX];
static const char* home;
static const char* in(int i, const char* name) { snprintf(room[i], sizeof room[i], "%s/%s", home, name); return room[i]; }
static void show(const char* what, long result) { printf("%s: %s\n", what, result < 0 ? strerror(errno) : "good"); }
#define SHOW(x) show(#x, x)

// The way of Unreal: every folder from the top, and one that cannot be made has to be there.
static int makeAll(const char* path) {
  char part[PATH_MAX];
  size_t n = 0;
  do {
    part[n] = path[n];
    part[++n] = 0;
    struct stat s;
    if ((path[n] == '/' || !path[n]) && mkdir(part, 0755) && (stat(part, &s) || !S_ISDIR(s.st_mode))) return -1;
  } while (path[n]);
  return 0;
}

static void look(const char* name) {
  struct stat s;
  const int r = lstat(in(3, name), &s);
  if (r) printf("  %s: %s\n", name, strerror(errno));
  else printf("  %s: %o, %ld bytes, %ld links, from %ld\n", name, s.st_mode, S_ISDIR(s.st_mode) ? 0 : (long)s.st_size, S_ISDIR(s.st_mode) ? 0 : (long)s.st_nlink, s.st_mtime < 1000000 ? (long)s.st_mtime : 0);
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  home = argv[1];
  umask(022);
  SHOW(makeAll(in(0, "config/Epic/Game")));
  int f = creat(in(0, "config/a.new"), 0644);
  show("creat", f);
  show("write", write(f, "settings", 8));
  close(f);
  SHOW(rename(in(0, "config/a.new"), in(1, "config/a.ini")));
  SHOW(link(in(0, "config/a.ini"), in(1, "config/b.ini")));
  SHOW(symlink("a.ini", in(0, "config/c.ini")));
  look("config/a.new"), look("config/a.ini"), look("config/c.ini");
  SHOW(truncate(in(0, "config/b.ini"), 3));
  SHOW(chmod(in(0, "config/b.ini"), 0600));
  SHOW(chown(in(0, "config/b.ini"), getuid(), getgid()));
  SHOW(lchown(in(0, "config/c.ini"), getuid(), getgid()));
  const struct utimbuf old = {5000, 6000};
  SHOW(syscall(SYS_utime, in(0, "config/b.ini"), &old));
  look("config/a.ini");
  const struct timeval newer[2] = {{7000, 0}, {8000, 0}};
  SHOW(syscall(SYS_utimes, in(0, "config/b.ini"), newer));
  look("config/a.ini");
  const struct timespec newest[2] = {{7000, 0}, {9000, 0}};
  SHOW(utimensat(AT_FDCWD, in(0, "config/b.ini"), newest, 0));
  look("config/a.ini");
  SHOW(faccessat(AT_FDCWD, in(0, "config/b.ini"), R_OK, 0));
  SHOW(renameat2(AT_FDCWD, in(0, "config/a.ini"), AT_FDCWD, in(1, "config/b.ini"), RENAME_NOREPLACE));
  struct statfs s;
  SHOW(statfs(in(0, "config"), &s));
  SHOW(chdir(in(0, "config")));
  SHOW(access("a.ini", F_OK));
  DIR* d = opendir(in(0, "config"));
  int count = 0;
  while (d && readdir(d)) count++;
  if (d) closedir(d);
  printf("%d entries\n", count);
  SHOW(unlink(in(0, "config/c.ini")));
  SHOW(rmdir(in(0, "config/Epic")));
  SHOW(rmdir(in(0, "config/Epic/Game")));
  SHOW(rmdir(in(0, "config/Epic")));
  look("config/Epic"), look("config/c.ini");
}
