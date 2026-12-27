#include <Zydis/Zydis.h>
#include <capstone/capstone.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <elf.h>
#include <string.h>
static double T(){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
int main(int c,char**v){for(int k=1;k<c;k++){FILE*f=fopen(v[k],"rb");fseek(f,0,2);long n=ftell(f);rewind(f);unsigned char*b=malloc(n);fread(b,1,n,f);
 Elf64_Ehdr*e=(void*)b;Elf64_Shdr*s=(void*)(b+e->e_shoff);char*nm=(char*)b+s[e->e_shstrndx].sh_offset;unsigned char*t=0;size_t z=0;
 for(int i=0;i<e->e_shnum;i++)if(!strcmp(nm+s[i].sh_name,".text")){t=b+s[i].sh_offset;z=s[i].sh_size;}
 ZydisDecoder d;ZydisDecoderInit(&d,ZYDIS_MACHINE_MODE_LONG_64,ZYDIS_STACK_WIDTH_64);ZydisDecodedInstruction I;ZydisDecodedOperand O[ZYDIS_MAX_OPERAND_COUNT];
 double a=T();size_t p=0,cnt=0,bad=0;static int seen[ZYDIS_MNEMONIC_MAX_VALUE+1];memset(seen,0,sizeof seen);while(p<z){if(ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d,t+p,z-p,&I,O))){p+=I.length;cnt++;seen[I.mnemonic]++;}else{p++;bad++;}}
 double tz=T()-a;int u=0;for(int i=0;i<=ZYDIS_MNEMONIC_MAX_VALUE;i++)u+=seen[i]>0;
 /* coverage by top N mnemonics */ 
 int cp[ZYDIS_MNEMONIC_MAX_VALUE+1];memcpy(cp,seen,sizeof cp);long acc=0;int n99=0,n999=0;for(int q=1;q<=u;q++){int bi=0;for(int i=0;i<=ZYDIS_MNEMONIC_MAX_VALUE;i++)if(cp[i]>cp[bi])bi=i;acc+=cp[bi];cp[bi]=0;if(!n99&&acc>=.99*cnt)n99=q;if(!n999&&acc>=.999*cnt)n999=q;}
 csh h;cs_open(CS_ARCH_X86,CS_MODE_64,&h);cs_option(h,CS_OPT_DETAIL,CS_OPT_ON);cs_insn*in=cs_malloc(h);const uint8_t*cp2=t;size_t sz=z;uint64_t ad=0;size_t cc=0,cb=0;a=T();
 while(sz){if(cs_disasm_iter(h,&cp2,&sz,&ad,in))cc++;else{cp2++;sz--;ad++;cb++;}}
 double tc=T()-a;
 printf("%s zydis insn %zu bad %zu %.2fs | capstone insn %zu bad %zu %.2fs | mnemonics %d, 99%%:%d 99.9%%:%d x87:%d\n",strrchr(v[k],'/')+1,cnt,bad,tz,cc,cb,tc,u,n99,n999,seen[ZYDIS_MNEMONIC_FLD]+seen[ZYDIS_MNEMONIC_FSTP]);}}
