#!/usr/bin/env python3
"""Complete Catalina's OpenCL AIR runtime for the Big Sur GL renderer's OpenCL.

The Big Sur GL renderer that Catalina guests run compiles OpenCL kernels to AIR with Catalina's
own GPUCompiler (3902, clang 902.14), whose runtime, libopencl_rt_osx_air2.2.a, was never used for
OpenCL on Catalina and is incomplete:

- math.metal.air is linked whole and calls __metal_frexp_* and __metal_ilogb_* for 8- and 16-wide
  vectors, which only Big Sur's Metal runtime defines, so every kernel using a math builtin failed
  to link (clBuildProgram -11). They are defined here by splitting the vector into the 4-wide
  variants Catalina has.
- acospi calls air.acopi.*, a misspelling of air.acospi.* that no backend lowers.
- 156 overloads Big Sur's runtime has are missing: vstore_halfN_rt* for N > 1, modf with a private
  or global pointer, remquo with a private pointer, and bitselect on floating-point types. They are
  written here in OpenCL C on the builtins Catalina does have.

Each addition is compiled with Catalina Xcode's own Metal toolchain and linked into the member that
holds its siblings. Usage: build-catalina-opencl-rt.py CATALINA_CLANG_DIR OUTPUT.a, where
CATALINA_CLANG_DIR is a Catalina guest's
/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3902/Libraries/lib/clang/902.14.
"""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

# libopencl_rt_osx_air2.2.a and opencl-c.h from Catalina 10.15.8 (GPUCompiler 3902, clang 902.14).
ORIGINAL_SHA256 = '94fad6274b0ace6cc809a1c7cb3a889d95fdd18722c219f8f4c4f7be61dc0036'
HEADER_SHA256 = 'af606c34f7c1de3891064235f1965d1109f76eb6eb5e8e07753a745c6ea2a389'
LAYOUT = ('e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-'
          'v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-'
          'v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32')


def wide_ir():
    def indices(start, end):
        return ', '.join(f'i32 {i}' for i in range(start, end))
    lines = [f'target datalayout = "{LAYOUT}"', 'target triple = "air64-apple-macosx10.15.0"', '']
    symbols = []
    for ty in ('half', 'float', 'double'):
        lines += [f'declare <4 x i32> @___metal_ilogb_v4{ty}(<4 x {ty}>, i32)',
                  f'declare <4 x {ty}> @___metal_frexp_v4{ty}_pthreadv4int32(<4 x {ty}>, <4 x i32>*)']
        for n, h in ((8, 4), (16, 8)):
            split = [f'  %lo = shufflevector <{n} x {ty}> %x, <{n} x {ty}> undef, <{h} x i32> <{indices(0, h)}>',
                     f'  %hi = shufflevector <{n} x {ty}> %x, <{n} x {ty}> undef, <{h} x i32> <{indices(h, n)}>']
            name = f'___metal_ilogb_v{n}{ty}'
            symbols.append(name)
            lines += [f'define <{n} x i32> @{name}(<{n} x {ty}> %x, i32 %m) {{', *split,
                      f'  %a = call <{h} x i32> @___metal_ilogb_v{h}{ty}(<{h} x {ty}> %lo, i32 %m)',
                      f'  %b = call <{h} x i32> @___metal_ilogb_v{h}{ty}(<{h} x {ty}> %hi, i32 %m)',
                      f'  %r = shufflevector <{h} x i32> %a, <{h} x i32> %b, <{n} x i32> <{indices(0, n)}>',
                      f'  ret <{n} x i32> %r', '}', '']
            name, half = f'___metal_frexp_v{n}{ty}_pthreadv{n}int32', f'___metal_frexp_v{h}{ty}_pthreadv{h}int32'
            symbols.append(name)
            lines += [f'define <{n} x {ty}> @{name}(<{n} x {ty}> %x, <{n} x i32>* %e) {{',
                      f'  %ea = alloca <{h} x i32>', f'  %eb = alloca <{h} x i32>', *split,
                      f'  %a = call <{h} x {ty}> @{half}(<{h} x {ty}> %lo, <{h} x i32>* %ea)',
                      f'  %b = call <{h} x {ty}> @{half}(<{h} x {ty}> %hi, <{h} x i32>* %eb)',
                      f'  %xa = load <{h} x i32>, <{h} x i32>* %ea', f'  %xb = load <{h} x i32>, <{h} x i32>* %eb',
                      f'  %xe = shufflevector <{h} x i32> %xa, <{h} x i32> %xb, <{n} x i32> <{indices(0, n)}>',
                      f'  store <{n} x i32> %xe, <{n} x i32>* %e',
                      f'  %r = shufflevector <{h} x {ty}> %a, <{h} x {ty}> %b, <{n} x i32> <{indices(0, n)}>',
                      f'  ret <{n} x {ty}> %r', '}', '']
    # Catalina's acospi calls air.acopi.*, an intrinsic no backend knows, so a kernel using it
    # compiled but its pipeline failed (clCreateKernel -48). Forward to air.acospi.*.
    for ty, suffix in (('half', 'f16'), ('float', 'f32'), ('double', 'f64')):
        for n in ('', '2', '3', '4', '8', '16'):
            vector, name = (f'<{n} x {ty}>' if n else ty), (f'v{n}{suffix}' if n else suffix)
            symbols.append(f'air.acopi.{name}')
            lines += [f'declare {vector} @air.acospi.{name}({vector})',
                      f'define {vector} @air.acopi.{name}({vector} %x) #0 {{',
                      f'  %r = call {vector} @air.acospi.{name}({vector} %x)', f'  ret {vector} %r', '}', '']
    lines += ['attributes #0 = { alwaysinline nounwind readnone }', '']
    lines += ['!llvm.module.flags = !{!0, !1}', '!llvm.ident = !{!2}', '!air.version = !{!3}',
              '!0 = !{i32 2, !"SDK Version", [3 x i32] [i32 10, i32 15, i32 6]}',
              '!1 = !{i32 1, !"wchar_size", i32 4}',
              '!2 = !{!"Apple LLVM version 902.14 (metalfe-902.14.11)"}', '!3 = !{i32 2, i32 2, i32 0}', '']
    return '\n'.join(lines), symbols


def missing_overloads():
    """OpenCL C for the overloads Catalina's runtime lacks, by the archive member they join."""
    o = '__attribute__((overloadable))'
    head = '#pragma OPENCL EXTENSION cl_khr_fp64 : enable\n#pragma OPENCL EXTENSION cl_khr_fp16 : enable\n'
    store = []
    for n in (2, 3, 4, 8, 16):
        for mode in ('rte', 'rtn', 'rtp', 'rtz'):
            for ty in ('float', 'double'):
                for space in ('', '__local ', '__global '):
                    body = ' '.join(f'vstore_half_{mode}(v.s{"0123456789abcdef"[i]}, 0, p + o * {n} + {i});'
                                    for i in range(n))
                    store.append(f'void {o} vstore_half{n}_{mode}({ty}{n} v, size_t o, {space}half *p) {{ {body} }}')
    math, relational = [], []
    for ty, bits, suffix, zero in (('half', 'ushort', 'f16', '0.0h'), ('float', 'uint', 'f32', '0.0f'),
                                   ('double', 'ulong', 'f64', '0.0')):
        for space in ('', '__global '):
            math.append(f'{ty} {o} modf({ty} x, {space}{ty} *i) '
                        f'{{ {ty} w = trunc(x); *i = w; return copysign(isinf(x) ? {zero} : x - w, x); }}')
        for n in ('', '2', '3', '4', '8'):
            vector, integer, unsigned = ty + n, 'int' + n, bits + n
            intrinsic = f'air.remquo.{"v" + n if n else ""}{suffix}'
            math += [f'{vector} air_remquo_{vector}({vector}, {vector}, {integer} *) __asm("{intrinsic}");',
                     f'{vector} {o} remquo({vector} x, {vector} y, {integer} *q) '
                     f'{{ return air_remquo_{vector}(x, y, q); }}']
            relational.append(f'{vector} {o} bitselect({vector} a, {vector} b, {vector} c) '
                              f'{{ return as_{vector}(bitselect(as_{unsigned}(a), as_{unsigned}(b), as_{unsigned}(c))); }}')
    return {'vector-data-load-and-store.metal.air': head + '\n'.join(store) + '\n',
            'math.metal.air': head + '\n'.join(math) + '\n',
            'relational.metal.air': head + '\n'.join(relational) + '\n'}


# BSD archive with a classic __.SYMDEF, laid out as Apple's tools lay these out: member data
# 8-byte aligned, names padded with NULs only as far as that needs. read() and write() round-trip
# Catalina's own archives byte for byte.
def read(data):
    if data[:8] != b'!<arch>\n':
        raise ValueError('not an archive')
    position, members = 8, []
    while position < len(data):
        header = data[position:position+60]
        name, size = header[:16].decode().strip(), int(header[48:58])
        body = data[position+60:position+60+size]
        if name.startswith('#1/'):
            length = int(name[3:])
            name, body = body[:length].rstrip(b'\0').decode(), body[length:]
        members.append((position, name, body))
        position += 60 + size + (size & 1)
    return members


def symbol_table(body):
    size = struct.unpack_from('<I', body)[0]
    entries = [struct.unpack_from('<II', body, 4+i) for i in range(0, size, 8)]
    strings = body[8+size:8+size+struct.unpack_from('<I', body, 4+size)[0]]
    return [(strings[index:strings.index(b'\0', index)].decode(), offset) for index, offset in entries]


def member_header(name, size, at):
    raw = name.encode()
    while (at + 60 + len(raw)) % 8:
        raw += b'\0'
    mode = b'0' if name == '__.SYMDEF' else b'644'
    return (f'#1/{len(raw):<13}'.encode() + b'0'.ljust(12) + b'0'.ljust(6) + b'0'.ljust(6) + mode.ljust(8) +
            str(len(raw) + size).ljust(10).encode() + b'`\n' + raw)


def write(members, symbols):
    strings, index = b'', {}
    for symbol, _ in symbols:
        if symbol not in index:
            index[symbol] = len(strings)
            strings += symbol.encode() + b'\0'
    while len(strings) % 8:
        strings += b'\0'
    table_size = 4 + 8*len(symbols) + 4 + len(strings)
    offsets, position = {}, 8 + len(member_header('__.SYMDEF', 0, 8)) + table_size
    position += position & 1
    for name, body in members:
        offsets[name] = position
        position += len(member_header(name, len(body), position)) + len(body)
        position += position & 1
    table = (struct.pack('<I', 8*len(symbols)) +
             b''.join(struct.pack('<II', index[symbol], offsets[name]) for symbol, name in symbols) +
             struct.pack('<I', len(strings)) + strings)
    out = b'!<arch>\n' + member_header('__.SYMDEF', len(table), 8) + table
    out += b'\n' * (len(out) & 1)
    for name, body in members:
        assert len(out) == offsets[name]
        out += member_header(name, len(body), len(out)) + body
        out += b'\n' * (len(out) & 1)
    return out


def build(clang, output):
    source = Path(__file__).resolve().parents[1]
    clang = Path(clang)
    data = (clang/'lib/darwin/libopencl_rt_osx_air2.2.a').read_bytes()
    header = clang/'include/opencl-c.h'
    if (hashlib.sha256(data).hexdigest() != ORIGINAL_SHA256 or
            hashlib.sha256(header.read_bytes()).hexdigest() != HEADER_SHA256):
        raise ValueError('Not Catalina GPUCompiler 3902 (clang 902.14)')
    members = read(data)
    byoffset = {position: name for position, name, _ in members}
    symbols = [(symbol, byoffset[offset]) for symbol, offset in symbol_table(members[0][2])]
    bodies = {name: body for _, name, body in members[1:]}
    if write(list(bodies.items()), symbols) != data:
        raise ValueError('Archive layout not reproduced')
    tools = source/'resources/xcode/XcodeCatalina.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin'
    target = ['-target', 'air64-apple-macosx10.15.0', '-O2', '-c']
    ir, wide = wide_ir()
    with tempfile.TemporaryDirectory(prefix='vim-opencl-rt-') as temporary:
        work = Path(temporary)
        additions = {'math.metal.air': []}
        (work/'wide.ll').write_text(ir)
        (work/'include').mkdir()
        (work/'include/opencl-c.h').write_bytes(header.read_bytes())
        # Relative names from the work directory: module IDs carry them, and the output must not
        # depend on the temporary directory's name.
        subprocess.run([str(tools/'metal'), '-x', 'ir', *target, 'wide.ll', '-o', 'wide.air'], cwd=work, check=True)
        additions['math.metal.air'].append(work/'wide.air')
        for index, (member, text) in enumerate(missing_overloads().items()):
            # From standard input, so no source path (the temporary directory) is recorded.
            subprocess.run([str(tools/'metal'), '-x', 'cl', '-cl-std=CL1.2', '-I', 'include',
                            '-Xclang', '-finclude-default-header', '-Xclang', '-cl-ext=+cl_khr_fp16,+cl_khr_fp64',
                            *target, '-', '-o', f'missing{index}.air'], input=text.encode(), cwd=work, check=True)
            additions.setdefault(member, []).append(work/f'missing{index}.air')
        defined = set(symbol for symbol, _ in symbols)
        for member, modules in additions.items():
            (work/'member.air').write_bytes(bodies[member])
            subprocess.run([str(tools/'air-link'), 'member.air', *(module.name for module in modules),
                            '-o', 'merged.air'], cwd=work, check=True)
            before = set(nm(tools, work/'member.air'))
            after = nm(tools, work/'merged.air')
            new = [symbol for symbol in after if symbol not in before]
            if set(new) & defined:
                raise ValueError('Addition redefines an existing runtime symbol')
            bodies[member] = (work/'merged.air').read_bytes()
            symbols += [(symbol, member) for symbol in new]
            defined.update(new)
        if not set(wide) <= defined:
            raise ValueError('air-link lost a wide math or acospi function')
    Path(output).write_bytes(write(list(bodies.items()), symbols))
    return Path(output)


def nm(tools, path):
    lines = subprocess.run([str(tools/'air-nm'), str(path)], check=True, capture_output=True, text=True).stdout
    return [line.split()[-1] for line in lines.splitlines() if line.split()[-2:-1] == ['T']]


if __name__ == '__main__':
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    print(build(sys.argv[1], sys.argv[2]))
