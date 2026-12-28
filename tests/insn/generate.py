#!/usr/bin/env python3
"""Writes the instruction test cases as assembly plus a table for the driver.

Every case is a tiny function. The driver runs it on random registers, flags and
memory, on a real x86 processor and as recompiled ARM64 code, and compares the
complete result. r15 points at a 256-byte buffer, rsp at the middle of a stack.
"""
import sys

CF, PF, AF, ZF, SF, OF = 1, 4, 16, 64, 128, 2048
ALL = CF | PF | AF | ZF | SF | OF
cases = []  # (assembly, flags to compare, kind)


def case(asm, flags=ALL, kind="i"):
    cases.append((asm, flags, kind))


R = {8: ("al", "cl", "r9b"), 16: ("ax", "cx", "r9w"), 32: ("eax", "ecx", "r9d"), 64: ("rax", "rcx", "r9")}
P = {8: "byte", 16: "word", 32: "dword", 64: "qword"}

# --- arithmetic and logic
for w, (a, c, r9) in R.items():
    m = f"{P[w]} ptr [r15+24]"
    for op in ("add", "sub", "adc", "sbb", "cmp", "and", "or", "xor", "test"):
        fl = ALL & ~AF if op in ("and", "or", "xor", "test") else ALL
        for x, y in ((a, c), (r9, a), (m, a), (a, m)) if op != "test" else ((a, c), (m, a)):
            case(f"{op} {x}, {y}", fl)
        case(f"{op} {a}, 0x5b", fl)
        case(f"{op} {m}, -3", fl)
    for op in ("inc", "dec", "neg"):
        case(f"{op} {a}"); case(f"{op} {m}")
    case(f"not {a}"); case(f"not {m}")
    case(f"xadd {a}, {c}"); case(f"xadd {m}, {c}"); case(f"lock xadd {m}, {c}")
    case(f"xchg {a}, {c}"); case(f"xchg {m}, {c}")
    for op in ("add", "sub", "and", "or", "xor"):
        case(f"lock {op} {m}, {c}", ALL if op in ("add", "sub") else ALL & ~AF)
    case(f"lock inc {m}"); case(f"lock dec {m}")
    for pre in ("", "lock "):
        case(f"{pre}cmpxchg {m}, {c}")
        case(f"mov {a}, {m}\n {pre}cmpxchg {m}, {c}")
    for op in ("shl", "shr", "sar", "rol", "ror"):
        keep = ALL & ~AF
        for n in (1, 3, w - 1):
            case(f"{op} {a}, {n}", keep if n == 1 else keep & ~OF)
        case(f"{op} {m}, 5", keep & ~OF)
        # A count in cl is compared only while the result is defined for every flag.
        case(f"and cl, {min(w, 32) - 1 if w < 64 else 63}\n {op} {a if w != 8 else 'r9b'}, cl", 0)
        case(f"and cl, 7\n {op} {r9}, cl\n setc bl", keep & ~OF)
        case(f"xor ecx, ecx\n cmp rsi, rdi\n {op} {r9}, cl")
    case(f"mul {r9}", CF | OF); case(f"imul {r9}", CF | OF); case(f"mul {m}", CF | OF)
    if w > 8:
        case(f"imul {a}, {c}", CF | OF); case(f"imul {a}, {m}, -77", CF | OF); case(f"imul {a}, {c}, 9", CF | OF)
        case(f"mov {c}, 0\n bsf {a}, {c}", ZF); case(f"bsf {a}, {c}", ZF); case(f"bsr {a}, {m}", ZF)
        case(f"popcnt {a}, {m}")
        for op in ("bt", "bts", "btr", "btc"):
            case(f"{op} {a}, 5", CF); case(f"{op} {a}, {c}", CF); case(f"{op} {m}, 7", CF)
            case(f"movsx {c}, cl\n {op} {P[w]} ptr [r15+64], {c}", CF)
            if op != "bt":
                case(f"lock {op} {m}, 6", CF); case(f"movsx {c}, cl\n lock {op} {P[w]} ptr [r15+64], {c}", CF)
        case(f"cmovb {a}, {c}"); case(f"cmovg {a}, {m}"); case(f"cmp {a}, {c}\n cmovle {a}, {c}")
    if w > 16:
        for op in ("shld", "shrd"):
            case(f"{op} {a}, {c}, 9", ALL & ~(AF | OF))
            case(f"{op} {m}, rdx, cl" if w == 64 else f"{op} {m}, edx, cl", 0)
        case(f"bswap {a}")
        case(f"lea {a}, [rcx+rdx*4-0x44]"); case(f"lea {a}, [r9+rsi]")
        case(f"lea {a}, [ecx+edx*4-0x44]"); case(f"lea {a}, [r9d-1]")

# The memory holds the expected pair (an exchange) or something else.
for op, (a, d), size in (("cmpxchg8b", ("eax", "edx"), 8), ("cmpxchg16b", ("rax", "rdx"), 16)):
    at = f"{'qword' if size == 8 else 'xmmword'} ptr [r15+48]"
    for pre in ("", "lock "):
        case(f"{pre}{op} {at}")
        case(f"mov {a}, [r15+48]\n mov {d}, [r15+{48 + size // 2}]\n {pre}{op} {at}")
        case(f"mov {a}, [r15+48]\n {pre}{op} {at}")
        case(f"mov {d}, [r15+{48 + size // 2}]\n {pre}{op} {at}\n setz r9b\n lahf")

for op in ("movzx eax, cl", "movzx eax, ch", "movzx ax, cl", "movsx eax, cx", "movsx rax, cl", "movsxd rax, ecx", "movzx r9d, word ptr [r15+3]",
           "movsx rdx, byte ptr [r15+9]", "mov ah, cl", "mov al, bh", "mov ax, cx", "mov eax, ecx", "lea rdx, [r15]\n mov byte ptr [rdx+1], ah", "mov r9, 0x123456789abcdef0",
           "mov qword ptr [r15+8], -5", "lahf", "sahf\n lahf", "pushfq\n pop rax", "std\n pushfq\n cld\n pop rax", "and ecx, 0x8d5\n push rcx\n popfq", "pushfq\n pop rax\n mov rdx, rax\n xor rax, 0x200000\n push rax\n popfq\n pushfq\n pop rax\n push rdx\n popfq\n xor rax, rdx",
           "cbw", "cwde", "cdqe", "cwd", "cdq", "cqo", "push rcx\n pop rdx", "push -9\n pop rax", "push qword ptr [r15]\n pop qword ptr [r15+40]",
           "lea rsi, [rsp-32]\n mov [rsi], rcx\n mov rdx, [rsp-32]", "push rbp\n mov rbp, rsp\n sub rsp, 32\n mov [rbp-8], rcx\n mov rax, [rbp-8]\n leave",
           "and ecx, 15\n mov rax, [r15+rcx*8]", "and ecx, 15\n mov [r15+rcx*4+16], edx"):
    case(op)
for cc in ("o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"):
    case(f"set{cc} al")
    case(f"cmp ecx, edx\n set{cc} al\n set{cc} [r15+2]")
    case(f"sub r9, rsi\n set{cc} dl")
    case(f"add cx, si\n j{cc} 1f\n inc rax\n1: nop")
    case(f"test ecx, edx\n j{cc} 1f\n inc rax\n1: nop", ALL & ~AF)
    case(f"dec r9d\n j{cc} 1f\n not rax\n1: nop")

# --- division; the driver keeps divisors away from faults
case("xor edx, edx\n or ecx, 1\n div ecx", 0); case("cdq\n or ecx, 2\n and ecx, 0x7fffffff\n idiv ecx", 0)
case("cqo\n or rcx, 2\n btr rcx, 63\n idiv rcx", 0); case("xor edx, edx\n or rcx, 1\n div rcx", 0)
case("bts rcx, 63\n btr rdx, 63\n div rcx", 0); case("bts ecx, 31\n btr edx, 31\n div ecx", 0)
case("bts rcx, 62\n btr rcx, 63\n sar rdx, 3\n idiv rcx", 0)
case("movzx eax, al\n or cl, 1\n div cl", 0); case("xor edx, edx\n or cx, 1\n div cx", 0); case("cwd\n or cx, 2\n and cx, 0x7fff\n idiv cx", 0)

# --- string moves
for op in ("movsb", "movsw", "movsd", "movsq", "stosb", "stosw", "stosd", "stosq"):
    case(f"lea rsi, [r15+64]\n lea rdi, [r15+8]\n and ecx, 7\n rep {op}")
    case(f"lea rdi, [r15+67]\n lea rsi, [r15+64]\n and ecx, 7\n rep {op}")
    case(f"lea rdi, [r15+16]\n lea rsi, [r15+80]\n {op}")

# --- switch through a jump table, calls, tail jumps
case("""and ecx, 7
 cmp ecx, 5
 ja 9f
 lea rdx, [rip+77f]
 movsxd rax, dword ptr [rdx+rcx*4]
 add rax, rdx
 jmp rax
1: mov eax, 11
 jmp 8f
2: mov eax, 22
 jmp 8f
3: mov eax, 33
 jmp 8f
9: mov eax, 99
8: xor edx, edx
 .pushsection .rodata
 .balign 4
77: .long 1b-77b, 2b-77b, 3b-77b, 1b-77b, 9b-77b, 2b-77b
 .popsection""")
case("call helper_add\n add rax, 3")
case("lea rdx, [rip+helper_add]\n call rdx\n add rax, 5")
case("jmp helper_add")
case("mov rax, qword ptr fs:0x28\n xor eax, eax")

for op in ("cmps", "scas"):
    for s, reg in (("b", "al"), ("w", "ax"), ("d", "eax"), ("q", "rax")):
        for pre in ("repe ", "repne ", ""):
            near = "mov rsi, r15\n lea rdi, [r15+16]\n and ecx, 7\n "
            case(f"{near}{pre}{op}{s}")
            case(f"{near}pcmpeqd xmm0, xmm0\n movdqu [r15], xmm0\n movdqu [r15+16], xmm0\n {pre}{op}{s}\n setb dl")

# --- MXCSR: rounding modes and flushing of denormals, back to the reset value afterwards
for mode in ("0x1f80", "0x3f80", "0x5f80", "0x7f80", "0x9fc0"):
    for op, kind in (("addps", "f"), ("mulss", "f"), ("divpd", "d"), ("cvtsd2ss", "d"), ("sqrtps", "f")):
        case(f"mov dword ptr [r15], {mode}\n ldmxcsr [r15]\n {op} xmm0, xmm1\n mov dword ptr [r15], 0x1f80\n ldmxcsr [r15]", ALL, kind)
case("mov dword ptr [r15], 0x3f80\n ldmxcsr [r15]\n mulps xmm0, xmm1\n stmxcsr [r15+4]\n and dword ptr [r15+4], 0xffc0\n mov dword ptr [r15], 0x1f80\n ldmxcsr [r15]", ALL, "f")
case("mov ecx, 0x00400001\n movd xmm1, ecx\n mov dword ptr [r15], 0x9fc0\n ldmxcsr [r15]\n addss xmm0, xmm1\n mulss xmm1, xmm1\n mov dword ptr [r15], 0x1f80\n ldmxcsr [r15]", ALL, "f")

# --- SSE
MV = ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd")
for op in MV:
    case(f"{op} xmm0, xmm1"); case(f"{op} xmm0, [r15+32]"); case(f"{op} [r15+48], xmm1")
for op in ("movss", "movsd", "movq", "movlps", "movhps", "movlpd", "movhpd", "movd"):
    case(f"{op} xmm0, [r15+16]"); case(f"{op} [r15+20], xmm1")
for op in ("movss xmm0, xmm1", "movsd xmm0, xmm1", "movq xmm0, xmm1", "movq rax, xmm1", "movq xmm0, rcx", "movd xmm0, ecx", "movd eax, xmm1", "movhlps xmm0, xmm1", "movlhps xmm0, xmm1",
           "movmskps eax, xmm1", "movmskpd eax, xmm1", "pmovmskb eax, xmm1", "pextrw eax, xmm1, 5", "pinsrw xmm0, ecx, 3", "pinsrw xmm0, word ptr [r15+6], 6"):
    case(op)
INT = """andps andpd pand orps orpd por xorps xorpd pxor andnps andnpd pandn paddb paddw paddd paddq psubb psubw psubd psubq pmullw paddsb paddsw paddusb
paddusw psubsb psubsw psubusb psubusw pminub pmaxub pminsw pmaxsw pavgb pavgw pcmpeqb pcmpeqw pcmpeqd pcmpgtb pcmpgtw pcmpgtd pmulhw pmulhuw pmaddwd
pmuludq psadbw packsswb packuswb packssdw punpcklbw punpckhbw punpcklwd punpckhwd punpckldq punpckhdq punpcklqdq punpckhqdq unpcklps unpckhps unpcklpd unpckhpd"""
for op in INT.split():
    case(f"{op} xmm0, xmm1"); case(f"{op} xmm2, [r15+32]")
case("pxor xmm3, xmm3"); case("xorps xmm3, xmm3"); case("pcmpeqd xmm3, xmm3")
for op in ("psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"):
    for n in (1, 7, 15, 16, 33, 200):
        case(f"{op} xmm0, {n}")
    case(f"and ecx, 71\n movd xmm1, ecx\n {op} xmm0, xmm1"); case(f"{op} xmm0, xmm1")
for op in ("pslldq", "psrldq"):
    for n in (0, 1, 7, 15, 16, 40):
        case(f"{op} xmm0, {n}")
for op in ("pshufd", "pshuflw", "pshufhw", "shufps", "shufpd"):
    for n in (0x1b, 0xe4, 0x4e, 0x93, 0x02):
        case(f"{op} xmm0, xmm1, {n}")
    case(f"{op} xmm0, [r15+16], 0x39")
for op in """movshdup movsldup phaddw phaddd pabsb pabsw pabsd psignb psignw psignd pshufb pmaddubsw pmulhrsw pminsb pmaxsb pminuw pmaxuw pminsd pmaxsd pminud pmaxud
pmulld pmuldq pcmpeqq pcmpgtq packusdw ptest""".split():
    case(f"{op} xmm0, xmm1"); case(f"{op} xmm2, [r15+32]")
case("ptest xmm0, xmm0\n sete al"); case("movntdqa xmm0, [r15+32]"); case("movddup xmm0, xmm1"); case("movddup xmm0, qword ptr [r15+24]")
for sign in "zs":
    for shape, mem in (("bw", "qword"), ("bd", "dword"), ("bq", "word"), ("wd", "qword"), ("wq", "dword"), ("dq", "qword")):
        case(f"pmov{sign}x{shape} xmm0, xmm1"); case(f"pmov{sign}x{shape} xmm0, {mem} ptr [r15+9]")
for op in ("blendps", "blendpd", "pblendw", "palignr", "insertps"):
    for n in (0, 0x1b, 0xe4, 0x95, 5, 0x0f):
        case(f"{op} xmm0, xmm1, {n}")
    case(f"{op} xmm0, {'dword ptr' if op == 'insertps' else ''} [r15+16], 0x6a")
for op in ("blendvps", "blendvpd", "pblendvb"):
    case(f"{op} xmm2, xmm1, xmm0"); case(f"{op} xmm2, [r15+16], xmm0")
for op, reg, mem in (("extractps", "eax", "dword"), ("pextrb", "eax", "byte"), ("pextrd", "eax", "dword"), ("pextrq", "rax", "qword")):
    for n in (0, 1, 3, 6):
        case(f"{op} {reg}, xmm1, {n}"); case(f"{op} {mem} ptr [r15+12], xmm1, {n}")
for op, reg, mem in (("pinsrb", "ecx", "byte"), ("pinsrd", "ecx", "dword"), ("pinsrq", "rcx", "qword")):
    for n in (0, 1, 3, 6):
        case(f"{op} xmm0, {reg}, {n}"); case(f"{op} xmm0, {mem} ptr [r15+12], {n}")
for reg, sources in (("eax", ("cl", "cx", "ecx", "byte ptr [r15+3]", "dword ptr [r15+8]")), ("rax", ("cl", "rcx", "qword ptr [r15+8]"))):
    for source in sources:
        case(f"crc32 {reg}, {source}")
# Kind f/d: registers hold floats/doubles; a NaN result only has to be a NaN,
# because the sign and payload of a NaN differ between x86 and ARM (docs 7.2).
for op in ("add", "sub", "mul", "div", "min", "max", "sqrt"):
    for sfx, kind, mem in (("ps", "f", "xmmword"), ("ss", "f", "dword"), ("pd", "d", "xmmword"), ("sd", "d", "qword")):
        case(f"{op}{sfx} xmm0, xmm1", ALL, kind); case(f"{op}{sfx} xmm2, {mem} ptr [r15+32]", ALL, kind)
for sfx, kind in (("ps", "f"), ("pd", "d")):
    for op in ("hadd", "hsub", "addsub"):
        case(f"{op}{sfx} xmm0, xmm1", ALL, kind); case(f"{op}{sfx} xmm2, [r15+32]", ALL, kind)
    for n in (0x7f, 0x31, 0xff, 0x13, 0xf0):
        case(f"dp{sfx} xmm0, xmm1, {n}", ALL, kind)
    for n in range(0, 13, 1):
        case(f"round{sfx} xmm0, xmm1, {n}", ALL, kind)
        case(f"round{'ss' if kind == 'f' else 'sd'} xmm0, xmm1, {n}", ALL, kind)
for pred in range(8):
    for sfx, kind in (("ps", "f"), ("ss", "f"), ("pd", "d"), ("sd", "d")):
        case(f"cmp{sfx} xmm0, xmm1, {pred}", ALL, kind)
for op, kind in (("ucomiss", "f"), ("comiss", "f"), ("ucomisd", "d"), ("comisd", "d")):
    case(f"{op} xmm0, xmm1", ALL, kind)
    case(f"{op} xmm0, xmm1\n seta al\n setnp ah\n jbe 1f\n inc rdx\n1: nop", ALL, kind)
for op, kind in (("cvttss2si eax, xmm1", "f"), ("cvttss2si rax, xmm1", "f"), ("cvttsd2si eax, xmm1", "d"), ("cvttsd2si rax, xmm1", "d"), ("cvtss2si eax, xmm1", "f"), ("cvtss2si rax, xmm1", "f"),
                 ("cvtsd2si eax, xmm1", "d"), ("cvtsd2si rax, xmm1", "d"), ("cvttps2dq xmm0, xmm1", "f"), ("cvtps2dq xmm0, xmm1", "f"), ("cvttpd2dq xmm0, xmm1", "d"), ("cvtpd2dq xmm0, xmm1", "d"),
                 ("cvtsi2ss xmm0, ecx", "f"), ("cvtsi2ss xmm0, rcx", "f"), ("cvtsi2sd xmm0, ecx", "d"), ("cvtsi2sd xmm0, qword ptr [r15]", "d"), ("cvtdq2ps xmm0, xmm1", "f"), ("cvtdq2pd xmm0, xmm1", "d"),
                 ("cvtdq2pd xmm0, qword ptr [r15]", "d"), ("cvtss2sd xmm0, xmm1", "f"), ("cvtss2sd xmm0, dword ptr [r15+32]", "f"), ("cvtsd2ss xmm0, xmm1", "d"), ("cvtps2pd xmm0, xmm1", "f"), ("cvtpd2ps xmm0, xmm1", "d")):
    case(op, ALL, kind)

# The approximations differ between processors: check that the error stays in bounds.
for op, back in (("rcp", "mulss xmm0, xmm1"), ("rsqrt", "mulss xmm0, xmm0\n mulss xmm0, xmm1")):
    for sfx in ("ss", "ps"):
        case(f"""and ecx, 0xffffff
 inc ecx
 cvtsi2ss xmm1, ecx
 {op}{sfx} xmm0, xmm1
 {back}
 mov eax, 0x3f7fc000
 movd xmm1, eax
 comiss xmm0, xmm1
 setae al
 mov edx, 0x3f802000
 movd xmm1, edx
 comiss xmm0, xmm1
 setbe dl
 {'movss xmm0, xmm2' if sfx == 'ss' else 'movaps xmm0, [r15]'}
 movaps xmm1, xmm0""")

# --- x87. Every case starts from a reset unit and leaves it empty, results go to memory.
def x87(asm, flags=ALL, kind="i"):
    case("fninit\n " + asm + "\n fninit", flags, kind)


A, B = "tbyte ptr [r15+32]", "tbyte ptr [r15+48]"
OUT = "tbyte ptr [r15+64]"
REAL = {"dword": "f", "qword": "d", "tbyte": "x"}
for control in ("", "0x7f", "0x27f", "0x77f", "0xb7f", "0xf7f", "0xe7f"):
    set_control = f"mov word ptr [r15], {control}\n fldcw word ptr [r15]\n " if control else ""
    for kind in "xy":
        for op in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"):
            x87(f"{set_control}fld {A}\n fld {B}\n {op} st, st(1)\n fstp {OUT}", ALL, kind)
        x87(f"{set_control}fld {A}\n fsqrt\n fstp {OUT}", ALL, kind)
        x87(f"{set_control}fld {A}\n frndint\n fstp {OUT}", ALL, kind)
        for p in ("dword", "qword"):
            x87(f"{set_control}fld {A}\n fstp {p} ptr [r15+64]", ALL, kind)
        for p in ("word", "dword", "qword"):
            x87(f"{set_control}fld {A}\n fistp {p} ptr [r15+64]", ALL, kind)
for p, kind in REAL.items():
    x87(f"fld {p} ptr [r15+32]\n fstp {OUT}", ALL, kind)
for p, kind in (("dword", "f"), ("qword", "d")):
    for op in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"):
        x87(f"fld {p} ptr [r15+32]\n {op} {p} ptr [r15+48]\n fstp {OUT}", ALL, kind)
for p in ("word", "dword", "qword"):
    x87(f"fild {p} ptr [r15+32]\n fstp {OUT}")
    x87(f"fld {A}\n fisttp {p} ptr [r15+64]", ALL, "x")
for p in ("word", "dword"):
    for op in ("fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr"):
        x87(f"fld {A}\n {op} {p} ptr [r15+48]\n fstp {OUT}", ALL, "x")
    x87(f"fld {A}\n ficomp {p} ptr [r15+48]\n fnstsw ax\n and eax, 0x7f00", ALL, "x")
for op in ("faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
    x87(f"fld {A}\n fld {B}\n fld1\n {op} st(2), st\n fstp {OUT}\n fstp tbyte ptr [r15+80]", ALL, "x")
for op in ("fcom st(1)", "fucom st(1)", "fcomp st(1)", "fucompp", "fcompp", "ftst", "fxam", "fcom qword ptr [r15+8]"):
    x87(f"fld {A}\n fld {B}\n {op}\n fnstsw ax\n and eax, 0x7f00", ALL, "x")
for op in ("fcomi", "fucomi", "fcomip", "fucomip"):
    x87(f"fld {A}\n fld {B}\n {op} st, st(1)\n seta al\n fstp {OUT}", ALL, "x")
    x87(f"fld {A}\n fld st(0)\n {op} st, st(1)", ALL, "x")
for cc in ("b", "nb", "e", "ne", "be", "nbe", "u", "nu"):
    x87(f"fld1\n fldz\n fcmov{cc} st, st(1)\n fstp {OUT}")
    x87(f"fld1\n fldz\n cmp rcx, rdx\n fcmov{cc} st, st(1)\n fstp {OUT}")
for op in ("fxch st(1)", "fxch st(2)", "fchs", "fabs", "fst st(2)", "fstp st(2)", "fstp st(0)", "fld st(1)", "ffreep st(0)", "fprem\n fnstsw ax\n and eax, 0x7f00"):
    x87(f"fldz\n fld {A}\n fld {B}\n {op}\n fstp {OUT}\n fstp tbyte ptr [r15+80]", ALL, "x")
    x87(f"fldz\n fld {A}\n fld {B}\n {op}\n fstp {OUT}\n fstp tbyte ptr [r15+80]", ALL, "y")
x87("mov word ptr [r15], cx\n and word ptr [r15], 0x0f3f\n fldcw word ptr [r15]\n fnstcw word ptr [r15+2]")
for op in ("fprem1\n fnstsw ax\n and eax, 0x7f00", "fscale", "fxtract"):
    for kind in "xy":
        x87(f"fldz\n fld {A}\n fld {B}\n {op}\n fstp {OUT}\n fstp tbyte ptr [r15+80]", ALL, kind)
        x87(f"fldz\n fild word ptr [r15+20]\n fidiv word ptr [r15+22]\n fild word ptr [r15+24]\n {op}\n fstp {OUT}\n fstp tbyte ptr [r15+80]", ALL, kind)
for op in ("fldpi", "fldl2t", "fldl2e", "fldlg2", "fldln2"):
    x87(f"{op}\n fstp {OUT}")
# Processors differ in the last bits of these, so the result is compared as a float.
OPERANDS = "fild word ptr [r15+20]\n fild word ptr [r15+22]\n fidiv word ptr [r15+24]\n"
for op in ("fpatan", "fabs\n fyl2x", "fsin", "fcos", "fsincos\n fstp dword ptr [r15+80]", "fptan\n fstp dword ptr [r15+80]"):
    x87(f"{OPERANDS} {op}\n fstp dword ptr [r15+64]")
for op in ("f2xm1", "fyl2xp1"):
    x87(f"fild word ptr [r15+20]\n fild word ptr [r15+22]\n fidiv dword ptr [r15+100]\n {op}\n fstp dword ptr [r15+64]".replace("fidiv dword ptr [r15+100]", "mov dword ptr [r15+100], 140000\n fidiv dword ptr [r15+100]"))
x87("fldz\n fld1\n fldcw word ptr [r15+20]\n fnstenv [r15+64]\n mov dword ptr [r15+72], 0\n mov dword ptr [r15+76], 0\n mov dword ptr [r15+80], 0\n mov dword ptr [r15+84], 0\n mov dword ptr [r15+88], 0\n fnstcw word ptr [r15]".replace("fldcw word ptr [r15+20]", "and word ptr [r15+20], 0x0f3f\n or word ptr [r15+20], 0x3f\n fldcw word ptr [r15+20]"))
x87("fld1\n fldz\n fnstenv [r15+64]\n fstp st(0)\n fldenv [r15+64]\n fnstsw word ptr [r15]\n and word ptr [r15], 0x3800\n mov dword ptr [r15+72], 0\n mov dword ptr [r15+76], 0\n mov dword ptr [r15+80], 0\n mov dword ptr [r15+84], 0\n mov dword ptr [r15+88], 0")
case("sub rsp, 536\n and rsp, -16\n fxsave [rsp]\n pxor xmm3, xmm3\n paddb xmm9, xmm1\n mov rdx, [rsp+168]\n mov rcx, [rsp+400]\n fxrstor [rsp]\n add rsp, 536".replace("sub rsp, 536\n and rsp, -16\n", "mov r9, rsp\n sub rsp, 536\n and rsp, -16\n").replace("add rsp, 536", "mov rsp, r9"))
for w in ("b", "w", "d", "q"):
    case(f"lea rsi, [r15+80]\n lea rdi, [r15+88]\n mov ecx, 7\n std\n rep movs{w}\n cld")
    case(f"lea rdi, [r15+88]\n mov ecx, 5\n std\n rep stos{w}\n cld")
case("lea rdi, [r15+88]\n lea rsi, [r15+33]\n std\n movsb\n movsd\n cld")
case("and ecx, 1\n jrcxz 1f\n inc rax\n1: nop"); case("shl rcx, 31\n jecxz 1f\n inc rax\n1: nop", 0)
x87("fldz\n fld1\n fnstsw word ptr [r15]\n and word ptr [r15], 0x3800")

with open(sys.argv[1], "w") as s:
    s.write(".intel_syntax noprefix\n.text\n.hidden helper_add\n.p2align 4\n.type helper_add,@function\nhelper_add: .cfi_startproc\n lea rax, [rdi+rsi]\n ret\n .cfi_endproc\n.size helper_add, .-helper_add\n")
    for i, (asm, _, _) in enumerate(cases):
        end = "" if asm.startswith("jmp") else " ret\n"
        s.write(f".p2align 4\n.globl t{i}\n.type t{i},@function\nt{i}: .cfi_startproc\n {asm}\n{end} .cfi_endproc\n.size t{i}, .-t{i}\n")
    s.write(".section .note.GNU-stack,\"\",@progbits\n")
with open(sys.argv[2], "w") as t:
    for i, (asm, flags, kind) in enumerate(cases):
        text = "; ".join(x.strip() for x in asm.split("\n")).replace("\\", "").replace('"', "'")
        t.write(f'T(t{i}, {flags}, \'{kind}\', "{text[:90]}")\n')
print(len(cases), "cases")
