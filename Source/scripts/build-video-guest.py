#!/usr/bin/env python3
"""Build guest PassthroughVideo runtime artifacts (x86_64 + i386):
  - VIMHardwareVideo.bundle  (macOS 10.8–26 VideoToolbox HW codec plugin, x86_64 + i386)
  - VideoToolbox             (macOS 10.8–10.15 auto-loader shim, x86_64 + i386)
  - VideoDecodeAcceleration  (macOS 10.6.3–10.13 VDA HW H.264 decoder, x86_64 + i386)
  - guest-video-relay        (macOS 10.14–26 virtio-serial org.vim.video multiplexer, x86_64)
The period XcodeMojave toolchain + MacOSX10.9.sdk are required (Rosetta on an Apple
silicon builder only); the plugin, VideoToolbox shim, and VDA framework are always fat
(x86_64 + i386). The built app never uses Rosetta.
"""
import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parents[1]
import sys
sys.path.insert(0, str(SOURCE / 'scripts'))
import period_toolchain


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(output):
    vdir = SOURCE / 'PassthroughVideo'
    inputs = {
        p.relative_to(SOURCE).as_posix(): sha(p)
        for p in sorted(vdir.iterdir())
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
    bundle = output / 'VIMHardwareVideo.bundle'
    binary = bundle / 'Contents/MacOS/VIMHardwareVideo'
    info_plist = bundle / 'Contents/Info.plist'
    shim = output / 'VideoToolbox'
    vda = output / 'VideoDecodeAcceleration'
    relay = output / 'guest-video-relay'
    if (receipt.is_file() and binary.is_file() and info_plist.is_file() and
            shim.is_file() and vda.is_file() and relay.is_file()):
        old = plistlib.loads(receipt.read_bytes())
        if (old.get('InputSHA256') == fingerprint and
                old.get('BinarySHA256') == sha(binary) and
                old.get('ShimSHA256') == sha(shim) and
                old.get('VDASHA256') == sha(vda) and
                old.get('RelaySHA256') == sha(relay)):
            return output

    output.mkdir(parents=True, exist_ok=True)
    clean_env = {
        k: v for k, v in os.environ.items()
        if k not in ('CFLAGS', 'CPPFLAGS', 'LDFLAGS', 'MACOSX_DEPLOYMENT_TARGET')
    }

    with tempfile.TemporaryDirectory(prefix='video-guest-', dir=output) as scratch:
        scratch = Path(scratch)

        # 1. VIMHardwareVideo.bundle (10.8–26, x86_64 + i386)
        cand = scratch / 'VIMHardwareVideo.bundle'
        (cand / 'Contents/MacOS').mkdir(parents=True)
        shutil.copyfile(vdir / 'Info.plist', cand / 'Contents/Info.plist')
        out_bin = cand / 'Contents/MacOS/VIMHardwareVideo'
        plugin_common = [
            '-O2', '-Wall', '-Wextra', '-Werror',
            '-Wno-deprecated-declarations', '-Wno-unused-function',
            '-mmacosx-version-min=10.8', '-fvisibility=hidden', '-dynamiclib',
            '-Wl,-install_name,/Library/Video/Plug-Ins/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo',
            '-I', str(vdir),
            str(vdir / 'passthrough-video-plugin.c'),
            '-framework', 'VideoToolbox', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
            '-framework', 'IOSurface', '-framework', 'IOKit', '-framework', 'CoreFoundation',
        ]
        plugin_x64 = scratch / 'VIMHardwareVideo-x86_64'
        subprocess.run(['xcrun', 'clang', '-arch', 'x86_64'] + plugin_common + ['-o', str(plugin_x64)],
                       check=True, env=clean_env)
        subprocess.run([
            'install_name_tool', '-change',
            '@rpath/libswiftCoreMedia.dylib',
            '/System/Library/Frameworks/CoreMedia.framework/Versions/A/CoreMedia',
            str(plugin_x64),
        ], check=True)
        plugin_i386 = scratch / 'VIMHardwareVideo-i386'
        subprocess.run([str(i386_cc), '-arch', 'i386', '-isysroot', str(i386_sdk)] + plugin_common +
                       ['-o', str(plugin_i386)], check=True, env=clean_env)
        subprocess.run(['lipo', '-create', str(plugin_x64), str(plugin_i386), '-output', str(out_bin)], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cand)], check=True)

        # 2. VideoToolbox auto-register shim (10.8–10.15, x86_64 + i386)
        # Build with XcodeMojave ld64 (split-seg v1, NO -not_for_dyld_shared_cache)
        # when available so macOS 10.8–10.15 update_dyld_shared_cache includes
        # VideoToolbox instead of ejecting AVFoundation/AppKit/WebKit from cache!
        cand_shim = scratch / 'VideoToolbox'
        shim_common = [
            '-O2', '-Wall', '-Wextra', '-Werror',
            '-mmacosx-version-min=10.8', '-dynamiclib',
            str(vdir / 'passthrough-video-shim.c'),
            '-Wl,-reexport_framework,VideoToolbox',
            '-Wl,-install_name,/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboX',
            '-Wl,-compatibility_version,1.0.0', '-Wl,-current_version,1.0.0',
        ]
        shim_x64 = scratch / 'VideoToolbox-x86_64'
        shim_x64_cmd = [str(i386_cc), '-arch', 'x86_64', '-isysroot', str(i386_sdk)]
        subprocess.run(shim_x64_cmd + shim_common + ['-o', str(shim_x64)],
                       check=True, env=clean_env)
        subprocess.run([
            'install_name_tool',
            '-id', '/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox',
            '-change',
            '/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox',
            '/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS',
            str(shim_x64),
        ], check=True)
        shim_i386 = scratch / 'VideoToolbox-i386'
        subprocess.run([str(i386_cc), '-arch', 'i386', '-isysroot', str(i386_sdk)] + shim_common +
                       ['-o', str(shim_i386)], check=True, env=clean_env)
        subprocess.run([
            'install_name_tool',
            '-id', '/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox',
            '-change',
            '/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox',
            '/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS',
            str(shim_i386),
        ], check=True)
        subprocess.run(['lipo', '-create', str(shim_x64), str(shim_i386), '-output', str(cand_shim)], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cand_shim)], check=True)

        # 3. VideoDecodeAcceleration.framework HW H.264 decoder (10.6.3–10.13, x86_64 + i386)
        cand_vda = scratch / 'VideoDecodeAcceleration'
        vda_common = [
            '-O2', '-Wall', '-Wextra', '-Werror',
            '-Wno-deprecated-declarations', '-Wno-unused-function',
            '-mmacosx-version-min=10.6', '-fvisibility=hidden', '-dynamiclib',
            '-Wl,-install_name,/System/Library/Frameworks/VideoDecodeAcceleration.framework/Versions/A/VideoDecodeAcceleration',
            '-Wl,-compatibility_version,1.0.0', '-Wl,-current_version,1.0.0',
            '-I', str(vdir),
            str(vdir / 'passthrough-vda.c'),
            '-framework', 'CoreVideo', '-framework', 'IOSurface', '-framework', 'IOKit', '-framework', 'CoreFoundation',
        ]
        vda_x64 = scratch / 'VideoDecodeAcceleration-x86_64'
        vda_x64_cmd = [str(i386_cc), '-arch', 'x86_64', '-isysroot', str(i386_sdk)]
        subprocess.run(vda_x64_cmd + vda_common + ['-o', str(vda_x64)],
                       check=True, env=clean_env)
        vda_i386 = scratch / 'VideoDecodeAcceleration-i386'
        subprocess.run([str(i386_cc), '-arch', 'i386', '-isysroot', str(i386_sdk)] + vda_common +
                       ['-o', str(vda_i386)], check=True, env=clean_env)
        subprocess.run(['lipo', '-create', str(vda_x64), str(vda_i386), '-output', str(cand_vda)], check=True)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cand_vda)], check=True)

        # 4. guest-video-relay virtio-serial multiplexer (10.14–26, x86_64 daemon)
        cand_relay = scratch / 'guest-video-relay'
        subprocess.run([
            'xcrun', 'clang', '-O2', '-Wall', '-Wextra', '-Werror',
            '-Wno-deprecated-declarations',
            '-arch', 'x86_64', '-mmacosx-version-min=10.14',
            '-I', str(vdir),
            str(vdir / 'guest-video-relay.c'),
            '-framework', 'IOKit', '-framework', 'CoreFoundation',
            '-o', str(cand_relay),
        ], check=True, env=clean_env)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cand_relay)], check=True)

        if bundle.exists():
            shutil.rmtree(bundle)
        cand.replace(bundle)
        cand_shim.replace(shim)
        cand_vda.replace(vda)
        cand_relay.replace(relay)

    receipt.write_bytes(plistlib.dumps({
        'FormatVersion': 3,
        'InputSHA256': fingerprint,
        'BinarySHA256': sha(binary),
        'ShimSHA256': sha(shim),
        'VDASHA256': sha(vda),
        'RelaySHA256': sha(relay),
        'GuestArchitecture': 'x86_64+i386',
        'Inputs': inputs,
    }))
    return output


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, default=SOURCE / 'Build/PassthroughVideoGuestRuntime')
    a = p.parse_args()
    print(build(a.output))
