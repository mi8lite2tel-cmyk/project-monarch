#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
long call_lookup(uint64_t,int32_t*,const void*);void slow_stub(void);void fa(void);void fb(void);
typedef struct __attribute__((aligned(64))) {
  uint64_t gpr[16]; uint64_t rip; uint64_t fs_base; uint64_t gs_base; uint64_t text_base; uint64_t table_base;
  uint32_t nzcv; uint8_t pf_src; uint8_t af_src; uint8_t df; uint8_t in_fallback;
  uint32_t mxcsr; uint32_t tid; uint64_t shadow_top; 
  __attribute__((aligned(16))) uint8_t xmm[16][16]; uint8_t ymm_hi[16][16];
} GuestState;
static int32_t tab[8];
int main(){ for(int i=0;i<8;i++)tab[i]=(char*)slow_stub-(char*)tab; tab[1]=(char*)fa-(char*)tab;tab[7]=(char*)fb-(char*)tab;
 uint64_t B=0x140000; static GuestState S; S.text_base=B; uint64_t t[]={B+16,B+112,B+17,B+32,B+128,B-16,B+0x100000000};
 for(int i=0;i<7;i++)printf("%ld ",call_lookup(t[i],tab,&S)); puts("");
 printf("state %zu xmm@%zu text_base@%zu\n",sizeof(GuestState),offsetof(GuestState,xmm),offsetof(GuestState,text_base));}
