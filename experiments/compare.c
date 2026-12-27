#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef struct{float x,y,z,w;}V; struct N{struct N*next;int key,val;};
#ifdef __aarch64__
#define CALL4(f,D,S,M,NN) do{register long a asm("x0")=(long)(D),b asm("x1")=(long)(S),c asm("x2")=(long)(M),d asm("x3")=(NN);\
 asm volatile("bl " #f :"+r"(a),"+r"(b),"+r"(c),"+r"(d)::"x6","x10","x11","x12","x16","x17","x30","v0","v1","v2","v3","v4","v5","v6","memory","cc");}while(0)
static int fnd(struct N*p,int k){register long a asm("x0")=(long)p;register int b asm("w1")=k;register int r asm("w6");
 asm volatile("bl find_tso":"=r"(r),"+r"(a):"r"(b):"x16","x17","x30","memory","cc");return r;}
#else
void xf(V*,const V*,const float*,long);int find(struct N*,int);
#endif
static unsigned long h=14695981039346656037ul;static void H(const void*p,size_t n){const unsigned char*c=p;while(n--){h^=*c++;h*=1099511628211ul;}}
int main(){srand(1);static V s[64],d[64],e[64];float m[16];
 /* own LCG for identical inputs on both hosts */
 unsigned r=1;
 #define R() (r=r*1664525u+1013904223u)
 for(int it=0;it<20000;it++){int n=R()>>26;for(int i=0;i<n;i++)for(int j=0;j<4;j++){float v=((int)R())/65536.0f/((R()>>28)+1);((float*)&s[i])[j]=v;}
  for(int j=0;j<16;j++)m[j]=((int)R())/1e9f;
#ifdef __aarch64__
  CALL4(xf_naive,d,s,m,n);CALL4(xf_tso,e,s,m,n);if(memcmp(d,e,n*16)){puts("B != A");return 1;}CALL4(xf_relaxed,e,s,m,n);if(memcmp(d,e,n*16)){puts("C != A");return 1;}
#else
  xf(d,s,m,n);
#endif
  H(d,n*16);}
 struct N a[50];for(int i=0;i<50;i++){a[i].next=i<49?&a[i+1]:0;a[i].key=(i*7)%50;a[i].val=R();}
 for(int k=-3;k<55;k++){int v=
#ifdef __aarch64__
 fnd(a,k);
#else
 find(a,k);
#endif
 H(&v,4);}
 printf("%016lx\n",h);}
