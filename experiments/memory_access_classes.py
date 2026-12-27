import subprocess,re,sys,bisect
from collections import Counter
def run(*a): return subprocess.run(a,capture_output=True,text=True,errors='replace').stdout
for f in sys.argv[1:]:
    secs=[]
    for l in run('readelf','-SW',f).splitlines():
        m=re.match(r'\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)',l)
        if m: secs.append((m[1],int(m[2],16),int(m[3],16)))
    def sec(a):
        for n,s,z in secs:
            if s and s<=a<s+z: return n
        return ''
    st=set()
    for l in run('readelf','--debug-dump=frames',f).splitlines():
        m=re.search(r'FDE.*pc=([0-9a-f]+)\.\.',l)
        if m: st.add(int(m[1],16))
    T=Counter(); fn=[]
    def flush():
        if not fn: return
        fp=any(re.match(r'mov\s+%rsp,%rbp$',s) for s,_ in fn)
        stk=('%rsp','%rbp') if fp else ('%rsp',)
        esc=any((re.match(r'lea\s+[^ ]*\((%r[sb]p)',s) and re.search(r'\((%r[sb]p)',s)[1] in stk and not re.search(r',%rsp$',s)) or
                (re.match(r'mov\s+%rsp,%r',s) and not s.endswith('%rbp')) or (fp and re.match(r'mov\s+%rbp,%r(?!sp)',s)) for s,_ in fn)
        for s,raw in fn:
            op=s.split()[0]
            if op in('lock','bnd','notrack','rep','repz','repnz') and len(s.split())>1: op=s.split()[1]
            if op in('push','pop'): T['pushpop']+=1; continue
            if '(' not in s or op.startswith(('lea','nop','call','jmp','prefetch','endbr')): continue
            simd='%xmm' in s or '%ymm' in s
            b=re.search(r'\((%\w+)?',s)[1]
            if b in stk: k='stack_esc' if esc else 'stack_priv'
            elif b=='%rip':
                m=re.search(r'#\s*([0-9a-f]+)',raw); k='ro' if m and sec(int(m[1],16)).startswith(('.rodata','.got','.data.rel.ro')) else 'rw'
            else: k='heap'
            T[k]+=1; T['n']+=1; T[k+('_s' if simd else '_g')]+=1
            if simd: T['simd']+=1
        T['fn']+=1; T['fp']+=fp; fn.clear()
    p=subprocess.Popen(['objdump','-d','-w','-j','.text','--no-show-raw-insn',f],stdout=subprocess.PIPE,text=True,errors='replace')
    for l in p.stdout:
        m=re.match(r'\s*([0-9a-f]+):\s+(.*)',l)
        if not m: continue
        a=int(m[1],16)
        if a in st: flush()
        s=m[2].split('#')[0].strip()
        if s: fn.append((s,m[2]))
    flush(); n=T['n']
    print(f.split('/')[-1],'mem',n,'pushpop',T['pushpop'],'simd%% %.1f'%(100*T['simd']/n),' '.join('%s %.1f(simd %.1f)'%(k,100*T[k]/n,100*T[k+'_s']/n) for k in('stack_priv','stack_esc','ro','rw','heap')),'fp %.2f'%(T['fp']/T['fn']))
