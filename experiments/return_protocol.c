#include <stdio.h>
long t_ok(long,void*,long*),t_nopop(long,void*,long*),t_tamper(long,void*,long*);
int main(){static long st[64];long d;long r;
r=t_ok(10,st+60,&d);printf("with pop:    result %ld, guest rsp drift %ld\n",r,d);
r=t_nopop(10,st+60,&d);printf("without pop: result %ld, guest rsp drift %ld\n",r,d);
r=t_tamper(10,st+60,&d);printf("tampered:    result %ld (-1 = caught)\n",r);}
