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
        case(f"cmovb {a}, {c}"); case(f"cmovg {a}, {m}"); case(f"cmp {a}, {c}\n cmovle {a}, {c}")
    if w > 16:
        for op in ("shld", "shrd"):
            case(f"{op} {a}, {c}, 9", ALL & ~(AF | OF))
            case(f"{op} {m}, rdx, cl" if w == 64 else f"{op} {m}, edx, cl", 0)
        case(f"bswap {a}")
        case(f"lea {a}, [rcx+rdx*4-0x44]"); case(f"lea {a}, [r9+rsi]")

for op in ("movzx eax, cl", "movzx eax, ch", "movzx ax, cl", "movsx eax, cx", "movsx rax, cl", "movsxd rax, ecx", "movzx r9d, word ptr [r15+3]",
           "movsx rdx, byte ptr [r15+9]", "mov ah, cl", "mov al, bh", "mov ax, cx", "mov eax, ecx", "lea rdx, [r15]\n mov byte ptr [rdx+1], ah", "mov r9, 0x123456789abcdef0",
           "mov qword ptr [r15+8], -5", "cbw", "cwde", "cdqe", "cwd", "cdq", "cqo", "push rcx\n pop rdx", "push -9\n pop rax", "push qword ptr [r15]\n pop qword ptr [r15+40]",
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
# Kind f/d: registers hold floats/doubles; a NaN result only has to be a NaN,
# because the sign and payload of a NaN differ between x86 and ARM (docs 7.2).
for op in ("add", "sub", "mul", "div", "min", "max", "sqrt"):
    for sfx, kind, mem in (("ps", "f", "xmmword"), ("ss", "f", "dword"), ("pd", "d", "xmmword"), ("sd", "d", "qword")):
        case(f"{op}{sfx} xmm0, xmm1", ALL, kind); case(f"{op}{sfx} xmm2, {mem} ptr [r15+32]", ALL, kind)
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
