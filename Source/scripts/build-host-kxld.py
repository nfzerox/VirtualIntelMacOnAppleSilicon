#!/usr/bin/env python3
"""Build the source-native period linker prerequisite; not selected by the installer yet."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
source = Path(__file__).resolve().parents[1]
parser.add_argument('--output', type=Path, default=source / 'Build/NativeKXLD')
args = parser.parse_args()
output = args.output.resolve()
output.mkdir(parents=True, exist_ok=True)
vendor = source / 'vendor/source/kxld-prelink'
units = ('kxld kxld_array kxld_copyright kxld_demangle kxld_dict kxld_kext '
         'kxld_object kxld_reloc kxld_sect kxld_seg kxld_srcversion '
         'kxld_splitinfolc kxld_sym kxld_symtab kxld_util kxld_uuid '
         'kxld_vtable kxld_versionmin').split()
flags = ['-arch', 'arm64', '-arch', 'x86_64', '-mmacosx-version-min=11.0',
         '-O2', '-std=c99', '-Wall', '-Wextra', '-Wno-deprecated-declarations',
         '-DPRIVATE', '-D__ASSERT_MACROS_DEFINE_VERSIONS_WITHOUT_UNDERSCORES=1',
         '-I', str(vendor / 'libkern/libkern'), '-I', str(vendor / 'libkern/kxld')]
objects = []
for unit in units:
    obj = output / (unit + '.o')
    subprocess.run(['xcrun', 'clang', *flags, '-c',
                    str(vendor / 'libkern/kxld' / (unit + '.c')), '-o', str(obj)], check=True)
    objects.append(str(obj))
library = output / 'libhost-kxld.a'
subprocess.run(['xcrun', 'libtool', '-static', '-o', str(library), *objects], check=True)
probe = output / 'host-kxld-check'
subprocess.run(['xcrun', 'clang', *flags, str(source / 'probes/host-install-native-kxld.c'),
                str(library), '-lc++', '-o', str(probe)], check=True)
subprocess.run([str(probe)], check=True)
print(library)
