#include <stdio.h>
#include <math.h>
#include <string.h>
int main(){volatile float a=3e9f,n=NAN,z=0,i=INFINITY;int r1,r2;
#ifdef __x86_64__
 asm("cvttss2si %1,%0":"=r"(r1):"x"(a));asm("cvttss2si %1,%0":"=r"(r2):"x"(n));float m=n;float o=1;asm("minss %1,%0":"+x"(m):"x"(o));float q=i;asm("subss %0,%0":"+x"(q));
#else
 asm("fcvtzs %w0,%s1":"=r"(r1):"w"(a));asm("fcvtzs %w0,%s1":"=r"(r2):"w"(n));float m;float o=1;asm("fmin %s0,%s1,%s2":"=w"(m):"w"(n),"w"(o));float q;asm("fsub %s0,%s1,%s1":"=w"(q):"w"(i));
#endif
 unsigned u;memcpy(&u,&q,4);printf("cvt(3e9)=%d cvt(nan)=%d min(nan,1)=%f inf-inf=%08x\n",r1,r2,m,u);}
