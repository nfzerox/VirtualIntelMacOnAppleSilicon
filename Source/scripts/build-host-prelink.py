#!/usr/bin/env python3
"""Build the native offline period prelink candidate with the current public SDK."""
import argparse
from pathlib import Path
import subprocess
import sys

source = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, default=source / 'Build/NativePrelinkUniversal')
args = parser.parse_args()
output = args.output.resolve()
output.mkdir(parents=True, exist_ok=True)
vendor = source / 'vendor/source/oskext-prelink'
subprocess.run([sys.executable, str(source / 'scripts/build-host-kxld.py'), '--output', str(output / 'KXLD')], check=True)
flags = ['-arch', 'arm64', '-arch', 'x86_64', '-mmacosx-version-min=11.0', '-O2',
         '-DPRIVATE', '-D__ASSERT_MACROS_DEFINE_VERSIONS_WITHOUT_UNDERSCORES=1',
         '-Wno-deprecated-declarations']
for directory in (vendor / 'Compatibility', vendor / 'IOKitUser', vendor / 'kext_tools',
                  vendor / 'lzvn', source / 'vendor/source/kxld-prelink/libkern/libkern'):
    flags += ['-I', str(directory)]
units = [vendor / 'IOKitUser' / (name + '.c') for name in
         ('OSKext', 'OSKextVersion', 'cross_link', 'fat_util', 'macho_util', 'misc_util', 'printPList_new')]
units += [vendor / 'kext_tools/AppleLZSS.c', vendor / 'lzvn/lzvn_encode_base.c',
          vendor / 'IOKitUser/AdjustForNewSegmentLocation.cpp', source / 'tools/host-install-prelink.m']
objects = []
for unit in units:
    obj = output / (unit.stem + '.o')
    extra = ['-std=c++17'] if unit.suffix == '.cpp' else []
    if unit.suffix == '.m':
        extra += ['-fobjc-arc', '-Wall', '-Wextra', '-Werror', '-Werror=unguarded-availability-new']
    if unit.stem == 'AppleLZSS':
        extra += ['-include', 'sys/types.h']
    subprocess.run(['xcrun', 'clang++' if unit.suffix == '.cpp' else 'clang',
                    *flags, *extra, '-c', str(unit), '-o', str(obj)], check=True)
    objects.append(str(obj))
tool = output / 'host-prelink'
subprocess.run(['xcrun', 'clang++', '-arch', 'arm64', '-arch', 'x86_64',
                '-mmacosx-version-min=11.0', *objects, str(output / 'KXLD/libhost-kxld.a'),
                '-framework', 'Foundation', '-framework', 'IOKit', '-lz', '-o', str(tool)], check=True)
subprocess.run(['codesign', '--force', '--sign', '-', str(tool)], check=True)
subprocess.run(['codesign', '--verify', '--strict', str(tool)], check=True)
print(tool)
