#!/usr/bin/env python3
"""What Rosetta emits for x86 snippets: the comparison column for any slow row in cliffs.py.
Builds an ordinary x86_64 executable with each snippet between two marker constants, runs it under Rosetta, and has it search its own
executable memory for the markers in Rosetta's ahead-of-time translation, then disassembles what lies between them.
Usage: rosetta-emits.py ['<AT&T asm; ...>' ...]   With no arguments, a built-in list. Registers on entry: rcx, rdx, rsi point at buffers,
rax 0, rbx 7, xmm0-2 floats, xmm4-5 integers. Only Rosetta's ahead-of-time output is visible, not code it translates at run time."""
import os
import re
import subprocess
import sys
import tempfile
DEFAULT = [
    ("pshufd_odd", "pshufd $0x27,%xmm4,%xmm6"),
    ("pshufd_rev", "pshufd $0x1b,%xmm4,%xmm6"),
    ("mov_then_addps", "movaps %xmm0,%xmm2\naddps %xmm1,%xmm2"),
    ("shufps_c9_self", "shufps $0xc9,%xmm0,%xmm0"),
    ("shufps_93", "shufps $0x93,%xmm1,%xmm2"),
    ("saxpy_body", "movaps (%rcx,%rax,4),%xmm1\nmulps %xmm0,%xmm1\naddps (%rdx,%rax,4),%xmm1\nmovaps %xmm1,(%rsi,%rax,4)\naddq $4,%rax\ncmpq $64,%rax\njne .-23"),
    ("rcpss", "rcpss %xmm2,%xmm3"),
    ("rsqrtps", "rsqrtps %xmm1,%xmm2"),
    ("sqrtsd", "sqrtsd %xmm1,%xmm2"),
    ("cvtss2sd", "cvtss2sd %xmm1,%xmm2"),
    ("cvttsd2si", "cvttsd2si %xmm1,%rax"),
    ("dec_jnz", "movl $3,%r8d\ndecq %r8\njnz .-3"),
    ("mul32", "movdqa %xmm4,%xmm6\npmuludq %xmm5,%xmm6\npshufd $0xf5,%xmm4,%xmm7\npshufd $0xf5,%xmm5,%xmm3\npmuludq %xmm3,%xmm7"),
    ("x87_fild_fistp", "fildl 64(%rcx)\nfistpl 68(%rcx)"),
    ("rcl1", "rclq $1,%rbx"),
]
SNIPPETS = [(a, a.replace(";", "\n")) for a in sys.argv[1:]] or DEFAULT
work = tempfile.mkdtemp(prefix="rosetta-emits.")
os.chdir(work)
asm = [".text"]
for i, (name, body) in enumerate(SNIPPETS):
    asm += [f".globl _snip_{i}", ".p2align 4", f"_snip_{i}:", "    pushq %rbx",
            "    leaq _bufa(%rip),%rcx", "    leaq _bufb(%rip),%rdx", "    leaq _bufc(%rip),%rsi", "    xorl %eax,%eax", "    movl $7,%ebx",
            "    movaps (%rcx),%xmm0", "    movaps 16(%rcx),%xmm1", "    movaps 32(%rcx),%xmm2", "    movaps (%rdx),%xmm4", "    movaps 16(%rdx),%xmm5",
            f"    movabsq $0x11223344556677{i:02x},%r10"]
    asm += ["    " + l for l in body.split("\n")]
    asm += [f"    movabsq $0x88776655443322{i:02x},%r11", "    popq %rbx", "    ret"]
open("snips.s", "w").write("\n".join(asm) + "\n")
c = r'''
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
float bufa[4096] __attribute__((aligned(64))), bufb[4096] __attribute__((aligned(64))), bufc[4096] __attribute__((aligned(64)));
#define N %d
%s
static void (*const fns[N])(void) = {%s};
int main(void) {
    for (int i = 0; i < 4096; i++) { bufa[i] = 1.0f + i; bufb[i] = 2.0f + i; }
    for (int i = 0; i < N; i++) fns[i]();
    static uint32_t chunk[1 << 18];
    mach_vm_address_t addr = 0;
    int found = 0;
    uint64_t scanned = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &obj) != KERN_SUCCESS) break;
        if ((info.protection & VM_PROT_READ) && (info.protection & VM_PROT_EXECUTE) && size <= (256ULL << 20)) {
            for (mach_vm_address_t a = addr; a < addr + size; a += sizeof chunk) {
                mach_vm_size_t want = addr + size - a < sizeof chunk ? addr + size - a : sizeof chunk, got = 0;
                if (mach_vm_read_overwrite(mach_task_self(), a, want, (mach_vm_address_t)chunk, &got) != KERN_SUCCESS) continue;
                scanned += got;
                for (size_t w = 3; w + 1 < got / 4; w++) {
                    // Rosetta builds a 64-bit constant from the top: movz x10, #0x1122, lsl #48, then three movk, the last with 0x77ii
                    if ((chunk[w] & 0xFFFFE01Fu) != (0xF2800000u | 0x7700u << 5 | 10) || chunk[w - 3] != 0xD2E2244Au) continue;
                    unsigned id = chunk[w] >> 5 & 0xff;
                    if (id >= N) continue;
                    printf("snippet %%u at 0x%%llx region 0x%%llx size 0x%%llx prot %%d\n", id, (unsigned long long)(a + w * 4), (unsigned long long)addr, (unsigned long long)size, info.protection);
                    for (size_t e = w + 1; e < got / 4 && e < w + 200; e++) {
                        if (chunk[e] == 0xD2F10EEBu) break; // movz x11, #0x8877, lsl #48: the end marker
                        printf("W %%08x\n", chunk[e]);
                    }
                    found++;
                }
            }
        }
        addr += size;
    }
    printf("scanned %%llu MB, found %%d\n", (unsigned long long)(scanned >> 20), found);
    return 0;
}
''' % (len(SNIPPETS), "\n".join(f"void snip_{i}(void);" for i in range(len(SNIPPETS))), ", ".join(f"snip_{i}" for i in range(len(SNIPPETS))))
open("dump.c", "w").write(c)
subprocess.run(["clang", "-arch", "x86_64", "-O1", "-o", "dump", "dump.c", "snips.s"], check=True)
out = subprocess.run(["./dump"], capture_output=True, text=True, timeout=300).stdout
blocks, cur = {}, None
for line in out.splitlines():
    if line.startswith("snippet"):
        cur = int(line.split()[1]); blocks.setdefault(cur, []).append((line, []))
    elif line.startswith("W ") and cur is not None:
        blocks[cur][-1][1].append(line.split()[1])
    else:
        print(line)
for i, (name, body) in enumerate(SNIPPETS):
    if i not in blocks:
        print(f"== {name}: not found"); continue
    head, words = blocks[i][0]
    open("w.s", "w").write("\n".join(".long 0x" + w for w in words) + "\n")
    subprocess.run(["clang", "-target", "arm64-apple-macos11", "-c", "w.s", "-o", "w.o"], check=True)
    dis = subprocess.run(["otool", "-tv", "w.o"], capture_output=True, text=True).stdout.splitlines()[2:]
    print(f"== {name}: x86: {body.replace(chr(10), '; ')}   [{head.split(' at ')[1]}; copies {len(blocks[i])}]")
    for l in dis:
        print("   " + re.sub(r"^[0-9a-f]+\t", "", l))
