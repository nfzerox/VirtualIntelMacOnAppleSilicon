#!/usr/bin/env python3
"""Build the guest PassthroughOpenCL.framework binaries (x86_64 + i386) for macOS 10.6–10.14.

Produces:
  - OpenCL       (macOS 10.7–10.14: 114 _cl* + 41 _gcl* re-exported from OpenCS)
  - OpenCL-10.6  (macOS 10.6: 114 _cl*, no _gcl* re-exports)
Both are linked with period XcodeMojave ld64 (split-seg v1, NO
-not_for_dyld_shared_cache) when XcodeMojave + MacOSX10.9.sdk are present so
macOS 10.6–10.14 update_dyld_shared_cache includes OpenCL (and keeps AppKit,
HIToolbox, QuartzCore, CoreImage, and WebKit inside dyld_shared_cache instead
of ejecting the entire GUI stack!).
When the period XcodeMojave i386 toolchain + MacOSX10.9.sdk are present at build time,
both binaries are fat universal (x86_64 + i386) with real 32-bit GPU passthrough
(zero runtime Rosetta dependency for users).
"""
import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parents[1]
import sys
sys.path.insert(0, str(SOURCE / 'scripts'))
import period_toolchain


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(output):
    cl_dir = SOURCE / 'PassthroughOpenCL'
    inputs = {
        p.relative_to(SOURCE).as_posix(): sha(p)
        for p in sorted(cl_dir.iterdir())
        if p.is_file() and p.name != '.DS_Store'
    }
    for extra in (
        Path(__file__).resolve(),
        SOURCE / 'vendor/source/VMsvga2/AC/UCMethods.h',
        SOURCE / 'vendor/source/VMsvga2/vminclude/vim_passthrough_opengl.h',
    ):
        inputs[extra.relative_to(SOURCE).as_posix()] = sha(extra)

    i386_cc = period_toolchain.require(period_toolchain.SDK_109)
    i386_sdk = period_toolchain.SDK_109
    has_i386 = True  # Kept in the input fingerprint; there is no other build.

    tools = subprocess.check_output(['xcrun', 'clang', '--version'], text=True).split('InstalledDir:')[0]
    sdk_build = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-build-version'], text=True).strip()
    fingerprint = hashlib.sha256(
        plistlib.dumps({'Inputs': inputs, 'Compiler': tools, 'SDKBuild': sdk_build, 'HasI386': has_i386}, sort_keys=True)
    ).hexdigest()

    receipt = output / 'BuildReceipt.plist'
    bin_modern = output / 'OpenCL'
    bin_sl = output / 'OpenCL-10.6'
    if receipt.is_file() and bin_modern.is_file() and bin_sl.is_file():
        old = plistlib.loads(receipt.read_bytes())
        if (old.get('InputSHA256') == fingerprint and
                old.get('OpenCLSHA256') == sha(bin_modern) and
                old.get('OpenCL106SHA256') == sha(bin_sl)):
            return output

    output.mkdir(parents=True, exist_ok=True)
    clean_env = {
        k: v for k, v in os.environ.items()
        if k not in ('CFLAGS', 'CPPFLAGS', 'LDFLAGS', 'MACOSX_DEPLOYMENT_TARGET')
    }

    with tempfile.TemporaryDirectory(prefix='opencl-guest-', dir=output) as scratch:
        scratch = Path(scratch)
        common_flags = [
            '-O2', '-Wall', '-Wextra', '-Werror',
            '-Wno-deprecated-declarations', '-Wno-unused-function',
            '-fvisibility=hidden', '-dynamiclib',
            '-I', str(cl_dir),
            str(cl_dir / 'passthrough-opencl-client.c'),
            '-framework', 'IOKit', '-framework', 'CoreFoundation', '-framework', 'IOSurface',
            '-Wl,-install_name,/System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL',
            '-Wl,-compatibility_version,1.0.0', '-Wl,-current_version,2.3.19',
        ]
        cand_modern = scratch / 'OpenCL'
        cand_sl = scratch / 'OpenCL-10.6'
        # Generate TAPI v2 stub compatible with XcodeMojave's ld64 (emits split-seg v1
        # accepted by macOS 10.6–10.14 update_dyld_shared_cache for BOTH x86_64 and i386).
        gcl_syms = [
            line.strip() for line in (cl_dir / 'gcl_reexports.txt').read_text().splitlines()
            if line.strip() and not line.strip().startswith('#')
        ]
        tbd_v2 = scratch / 'OpenCS-v2.tbd'
        tbd_v2.write_text(
            '--- !tapi-tbd-v2\n'
            'archs:           [ i386, x86_64 ]\n'
            'platform:        macosx\n'
            'install-name:    /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS\n'
            'current-version: 2.3.19\n'
            'compatibility-version: 1.0\n'
            'exports:\n'
            '  - archs:       [ i386, x86_64 ]\n'
            '    symbols:     [ ' + ', '.join(gcl_syms) + ' ]\n'
            '...\n'
        )
        base_x64 = [str(i386_cc), '-arch', 'x86_64', '-isysroot', str(i386_sdk)] + common_flags
        x64_modern = scratch / 'OpenCL-x86_64'
        subprocess.run(
            base_x64 + [
                '-mmacosx-version-min=10.7',
                str(tbd_v2),
                f'-Wl,-reexported_symbols_list,{cl_dir / "gcl_reexports.txt"}',
                '-o', str(x64_modern),
            ],
            check=True,
            env=clean_env,
        )
        x64_sl = scratch / 'OpenCL-10.6-x86_64'
        subprocess.run(base_x64 + ['-mmacosx-version-min=10.6', '-o', str(x64_sl)], check=True, env=clean_env)

        base_i386 = [str(i386_cc), '-arch', 'i386', '-isysroot', str(i386_sdk)] + common_flags
        i386_modern = scratch / 'OpenCL-i386'
        subprocess.run(
            base_i386 + [
                '-mmacosx-version-min=10.7',
                str(tbd_v2),
                f'-Wl,-reexported_symbols_list,{cl_dir / "gcl_reexports.txt"}',
                '-o', str(i386_modern),
            ],
            check=True,
            env=clean_env,
        )
        i386_sl = scratch / 'OpenCL-10.6-i386'
        subprocess.run(base_i386 + ['-mmacosx-version-min=10.6', '-o', str(i386_sl)], check=True, env=clean_env)

        subprocess.run(['lipo', '-create', str(x64_modern), str(i386_modern), '-output', str(cand_modern)], check=True)
        subprocess.run(['lipo', '-create', str(x64_sl), str(i386_sl), '-output', str(cand_sl)], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cand_modern)], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cand_sl)], check=True)

        cand_modern.replace(bin_modern)
        cand_sl.replace(bin_sl)

    receipt.write_bytes(plistlib.dumps({
        'FormatVersion': 2,
        'InputSHA256': fingerprint,
        'OpenCLSHA256': sha(bin_modern),
        'OpenCL106SHA256': sha(bin_sl),
        'GuestArchitecture': 'x86_64+i386',
        'Inputs': inputs,
    }))
    return output


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, default=SOURCE / 'Build/PassthroughOpenCLGuestRuntime')
    a = p.parse_args()
    print(build(a.output))
