// Runs SQL in memory with an unmodified x86-64 libsqlite3.so.0 and prints every
// result row, query plan and error message.
#include "../common/guest_library.h"

#ifndef __x86_64__
#include <cerrno>
#include <cmath>
#include <ctime>
#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>
template <double (*F)(double)> static void real1(GuestState* s) { double x; memcpy(&x, s->xmm[0], 8); x = F(x); memcpy(s->xmm[0], &x, 8); }
static void chkFail(GuestState*) { fputs("stack protector\n", stderr); abort(); }
static void* memchrC(const void* p, int c, size_t n) { return (void*)memchr(p, c, n); }
static char* strrchrC(const char* p, int c) { return (char*)strrchr(p, c); }
static char* strchrC(const char* p, int c) { return (char*)strchr(p, c); }
static char* strchrnulC(const char* p, int c) { return (char*)strchrnul(p, c); }
static int openX(const char* path, int flags, int mode) { return open(path, flags, mode); }  // /dev/urandom
static long sysconfX(int) { return 4096; }  // only the page size is asked for
static time_t fixedTime(time_t* t) { if (t) *t = 0; return 0; }
const MonarchNative natives[] = {
    NATIVE(malloc), NATIVE(free), NATIVE(realloc), NATIVE(malloc_usable_size), NATIVE(memcpy), NATIVE(memset), NATIVE(memmove), NATIVE(memcmp),
    NATIVE(strcmp), NATIVE(strncmp), NATIVE(strlen), NATIVE(strcspn), NATIVE(getenv), NATIVE(getpid), NATIVE(__errno_location),
    NATIVE_AS(memchr, memchrC), NATIVE_AS(strrchr, strrchrC), NATIVE_AS(strchr, strchrC), NATIVE_AS(strchrnul, strchrnulC), NATIVE(strspn),
    NATIVE_AS(open64, openX), NATIVE(read), NATIVE(close), NATIVE_AS(sysconf, sysconfX), NATIVE_AS(time, fixedTime),
    {"sqrt", real1<sqrt>}, {"floor", real1<floor>}, {"ceil", real1<ceil>}, {"trunc", real1<trunc>}, {"__stack_chk_fail", chkFail},
};
const size_t nativeCount = sizeof natives / sizeof natives[0];
#endif

static U64 db;
static U64 lines, sum = 14695981039346656037ull;

static void emit(const char* text) {
  for (const char* p = text; *p; p++) sum = (sum ^ uint8_t(*p)) * 1099511628211ull;
  if (lines++ < 200 || lines % 997 == 0) puts(text);
}

static void sql(const std::string& text) {
  U64 st = 0, tail = 0;
  int rc = (int)callGuest("sqlite3_prepare_v2", {db, (U64)text.c_str(), (U64)-1, (U64)&st, (U64)&tail});
  if (rc) { emit(("error " + std::to_string(rc) + ": " + (const char*)callGuest("sqlite3_errmsg", {db})).c_str()); return; }
  while ((rc = (int)callGuest("sqlite3_step", {st})) == 100) {
    std::string row;
    int n = (int)callGuest("sqlite3_column_count", {st});
    for (int i = 0; i < n; i++) {
      auto* v = (const char*)callGuest("sqlite3_column_text", {st, (U64)i});
      row += (i ? "|" : "") + std::string(v ? v : "NULL");
    }
    emit(row.c_str());
  }
  int fin = (int)callGuest("sqlite3_finalize", {st});
  if (rc != 101) emit(("step " + std::to_string(rc) + "/" + std::to_string(fin) + ": " + (const char*)callGuest("sqlite3_errmsg", {db})).c_str());
}

int main(int argc, char** argv) {
  if (!setup(argc, argv)) { fputs("setup failed\n", stderr); return 1; }
  callGuest("sqlite3_config", {1});  // single thread: libc mutexes differ in size between x86 and ARM
  int rc = (int)callGuest("sqlite3_open", {(U64) ":memory:", (U64)&db});
  if (rc) { printf("open failed: %d\n", rc); return 1; }
  sql("select sqlite_version()");
  sql("create table truck(id integer primary key, name text, km integer, city text, unique(name))");
  sql("create index by_city on truck(city, km desc)");
  sql("create table job(id integer primary key, truck integer references truck(id), cargo text, pay integer check(pay > 0))");
  sql("create trigger t after insert on job begin update truck set km = km + new.pay % 97 where id = new.truck; end");
  sql("begin");
  sql("with recursive n(i) as (select 1 union all select i + 1 from n where i < 3000) insert into truck select i, 'truck-' || i, (i * 7919) % 100003, substr('AachenBergenCalaisDortmu', 1 + (i % 4) * 6, 6) from n");
  sql("with recursive n(i) as (select 1 union all select i + 1 from n where i < 9000) insert into job select i, 1 + (i * 31) % 3000, hex(i * 65537), 1 + (i * i) % 1009 from n");
  sql("commit");
  sql("select city, count(*), sum(km), min(name), max(km) from truck group by city order by 2 desc, 1");
  sql("select t.name, t.city, count(j.id) c, sum(j.pay) p from truck t join job j on j.truck = t.id where t.km between 1000 and 60000 group by t.id having p > 1500 order by p desc, t.name limit 40");
  sql("explain query plan select * from truck where city = 'Bergen' and km > 500 order by km");
  sql("select name from truck where name like '%99%' order by name collate nocase desc limit 25");
  sql("select id, km, rank() over (partition by city order by km desc) r, lag(name, 1, '-') over (order by id) from truck where id <= 60 order by id");
  sql("select group_concat(cargo, ',') from (select distinct substr(cargo, 1, 3) cargo from job order by 1 limit 50)");
  sql("select upper(name) || printf('%05d %x %s', id, km, quote(city)), length(name), instr(name, '-'), replace(name, 'truck', 'road') from truck where id % 377 = 0");
  sql("select id, cargo from job where truck in (select id from truck where city glob 'C*' and km % 13 = 5) order by cargo, id limit 60");
  sql("select json_group_array(json_object('id', id, 'n', name)) from truck where id < 6");
  sql("select value, key from json_each('[1,\"x\",null,{\"a\":[2,3]}]')");
  sql("delete from truck where id % 3 = 0");
  sql("update truck set city = 'Oslo' where km < 5000");
  sql("select count(*), sum(km), count(distinct city) from truck");
  sql("insert into job values (1, 1, 'dup', 5)");
  sql("insert into job values (null, 1, 'neg', -5)");
  sql("select nothing from nowhere");
  sql("select 9223372036854775807 + 0, -9223372036854775808, 7 / 2, -7 / 2, -7 % 3, 1 << 40, ~5, 5 & 3 | 8");
  sql("vacuum");
  sql("pragma integrity_check");
  sql("select * from truck order by random_free_key") ;
  sql("select id, name, km, city from truck order by city, km, id");
  sql("select a.id, b.id from job a join job b on a.pay = b.pay + 1 and a.truck < b.truck where a.id < 400 order by a.id, b.id");
  printf("%llu lines, hash %016llx, close %llu\n", (unsigned long long)lines, (unsigned long long)sum, (unsigned long long)callGuest("sqlite3_close", {db}));
  finish(argc, argv);
}
