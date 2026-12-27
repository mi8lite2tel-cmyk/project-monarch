import subprocess,re,sys,bisect
from collections import Counter
def run(*a): return subprocess.run(a,capture_output=True,text=True,errors='replace').stdout
for f in sys.argv[1:]:
    secs=[]
    for l in run('readelf','-SW',f).splitlines():
        m=re.match(r'\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s+\S+\s+(\S*)',l)
        if m: secs.append((m[1],int(m[2],16),int(m[3],16),m[4]))
    S={s[0]:s for s in secs}; t0=S['.text'][1]; tsz=S['.text'][2]
    iv=[]
    for l in run('readelf','--debug-dump=frames',f).splitlines():
        m=re.search(r'FDE.*pc=([0-9a-f]+)\.\.([0-9a-f]+)',l)
        if m:
            a,b=int(m[1],16),int(m[2],16)
            if t0<=a<t0+tsz: iv.append((a,b))
    iv.sort(); starts=[a for a,b in iv]
    def infde(x):
        i=bisect.bisect_right(starts,x)-1
        return i>=0 and x<iv[i][1]
    def sec(a):
        for n,s,z,fl in secs:
            if 's' and s<=a<s+z and s: return n
    c=Counter(); tot=0; cov=0; pad=0; 
    p=subprocess.Popen(['objdump','-d','-w','-j','.text','--no-show-raw-insn',f],stdout=subprocess.PIPE,text=True,errors='replace')
    prev=None; 
    rows=[]
    for l in p.stdout:
        m=re.match(r'\s*([0-9a-f]+):\s+(.*)',l)
        if not m: continue
        a=int(m[1],16); s=m[2].strip()
        if prev:
            n=a-prev[0]; ps=prev[1]
            ispad=re.match(r'(nop|xchg\s+%ax,%ax|int3|data16|cs nop)',ps)
            I=infde(prev[0])
            if I: cov+=n
            elif ispad: pad+=n
            else: c['uncov_bytes']+=n
        prev=(a,s)
        c['insn']+=1
        s2=s.split('#')[0].strip(); op=s2.split()[0]
        if op in('lock','bnd','notrack','rep','repz','repnz'):
            c['pfx_'+op]+=1
            op=s2.split()[1] if len(s2.split())>1 else op
        if op.startswith('call'):
            c['call_ind' if '*' in s2 else 'call_dir']+=1
        elif op.startswith('jmp') and '*' in s2: 
            c['jmp_ind']+=1
            if 'notrack' in s2: c['jmp_table']+=1
        if '(' in s2 and not op.startswith(('lea','nop')) and not op.startswith(('call','jmp')) and 'prefetch' not in op and op!='endbr64':
            simd='%xmm' in s2 or '%ymm' in s2
            packed=simd and re.match(r'v?(mov[au]p|movdq|movhp|movlp|addp|mulp|subp|andp|xorp|p)',op) is not None
            k='simd' if simd else 'gpr'
            m2=re.search(r'\((%\w+)?',s2); base=m2[1] or ''
            loc='other'
            if base in('%rsp',): loc='stack'
            elif base=='%rip':
                mm=re.search(r'#\s*([0-9a-f]+)',s); loc='rip_ro' if mm and (sec(int(mm[1],16)) or '').startswith(('.rodata','.got','.data.rel.ro')) else 'rip_rw'
            c['mem']+=1; c[f'mem_{k}']+=1; c['loc_'+loc]+=1; c[f'{k}_{loc}']+=1
            if packed: c['packed']+=1
    print('==',f.split('/')[-1],'text KB',tsz//1024,'FDE',len(iv),'cov%% %.2f pad%% %.2f uncov%% %.3f'%(100*cov/tsz,100*pad/tsz,100*c['uncov_bytes']/tsz))
    M=c['mem']
    print(' insn',c['insn'],'mem%% %.1f'%(100*M/c['insn']),'simd%%ofmem %.1f'%(100*c['mem_simd']/M))
    for k in('stack','rip_ro','rip_rw','other'): print('  %s %.1f%% (gpr %.1f simd %.1f)'%(k,100*c['loc_'+k]/M,100*c['gpr_'+k]/M,100*c['simd_'+k]/M))
    print(' calls dir',c['call_dir'],'ind',c['call_ind'],'jmp_ind',c['jmp_ind'],'jmp_table(notrack)',c['jmp_table'],'lock',c['pfx_lock'])
