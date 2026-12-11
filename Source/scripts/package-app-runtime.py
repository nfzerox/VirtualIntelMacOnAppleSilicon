#!/usr/bin/env python3
"""Stage an independent development app and its native runtime dependency closure.

Does not download, rebuild QEMU, edit the input app, or alter guest disks.
Ad-hoc signing is development-only; stock-host qualification is a separate gate.
"""
import argparse
import fnmatch
import hashlib
import os
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import tempfile
import build_freshness as freshness
from build_launch_policy import apply_launch_minimum, BINARY_MINIMUM, LAUNCH_MINIMUM


def stage_dependency_licenses(source, runtime):
    """Keep linked static libraries' notices alongside QEMU and the helper.

    Read the same checked-in source archive used by the dependency builder,
    not a builder's unpacked cache or a separately downloaded license copy.
    """
    notices = {
        'glib/COPYING': 'GLib-LGPL-2.1.txt',
        'glib/subprojects/libffi-3.5.2/LICENSE': 'libffi-LICENSE.txt',
        # COPYING is only a pointer; retain the actual upstream LICENCE text.
        'glib/subprojects/pcre2-10.46/LICENCE*': 'PCRE2-LICENCE.txt',
        'glib/subprojects/proxy-libintl-0.5/COPYING': 'proxy-libintl-COPYING.txt',
        'pixman/COPYING': 'pixman-COPYING.txt',
        'slirp/LICENSE': 'libslirp-LICENSE.txt',
        'sdl/LICENSE.txt': 'SDL2-LICENSE.txt',
        'sdl/src/hidapi/LICENSE-bsd.txt': 'SDL2-hidapi-BSD-LICENSE.txt',
        'sdl/src/video/yuv2rgb/LICENSE': 'SDL2-yuv2rgb-LICENSE.txt',
        'libusb/COPYING': 'libusb-LGPL-2.1.txt',
    }
    destination = runtime/'Licenses'
    destination.mkdir(parents=True, exist_ok=True)
    with tarfile.open(source/'vendor/qemu-dependency-sources.tar.gz') as archive:
        for pattern, name in notices.items():
            members = fnmatch.filter(archive.getnames(), pattern)
            if len(members) != 1:
                raise RuntimeError(f'Missing or ambiguous dependency notice: {pattern}')
            with archive.extractfile(members[0]) as original:
                (destination/name).write_bytes(original.read())


def extract_host_inputs(source, destination, archive_name='apple-silicon-host-inputs.tar.gz', manifest_name='apple-silicon-SHA256SUMS'):
    """Use the checked-in donor, never an untracked research extraction."""
    if not hasattr(tarfile, 'data_filter'):
        raise RuntimeError('Python with tarfile.data_filter is required (use Python 3.12 or later). '
                           'The Xcode-bundled Python 3.9 is not supported; archive safety checks must not be bypassed.')
    archive = source/'vendor'/archive_name
    manifest = source/'vendor'/manifest_name
    matches = [line.split()[0] for line in manifest.read_text().splitlines()
               if len(line.split()) == 2 and line.split()[1] == archive.name]
    if len(matches) != 1:
        raise RuntimeError('host donor checksum entry is missing or ambiguous')
    digest = hashlib.sha256()
    with archive.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    if digest.hexdigest() != matches[0]:
        raise RuntimeError('checked-in host donor archive checksum mismatch')
    with tarfile.open(archive, 'r:gz') as stream:
        # data filter preserves safe relative framework symlinks but rejects
        # paths/links escaping the new staging directory and special devices.
        stream.extractall(destination, filter='data')
    return digest.hexdigest()


def run(*args):
    return subprocess.check_output([str(x) for x in args], text=True).strip()


def public_configure_arguments(configurations):
    """Keep build options, not the builder's interpreter/engine cache paths."""
    paths = {'--python=': '${BUILD_PYTHON}', '-Dhvdbt_engine=': '${HYBRID_ENGINE}'}
    return {arch: [next((prefix + replacement for prefix, replacement in paths.items()
                         if argument.startswith(prefix)), argument)
                   for argument in arguments]
            for arch, arguments in configurations.items()}


def qemu_submodule_pin(qemu, path):
    """A QEMU submodule's pinned commit. The vendored tree (Source/vendor/qemu)
    records pins in QEMU_UPSTREAM beside it; a separate checkout has gitlinks."""
    manifest = Path(qemu).resolve().parent/'QEMU_UPSTREAM'
    if manifest.is_file():
        for line in manifest.read_text().splitlines():
            fields = line.split()
            if fields[:2] == ['submodule', path]:
                return fields[3]
    return run('git', '-C', qemu, 'rev-parse', 'HEAD:' + path)


def quiet_firmware(source, qemu, candidate=None):
    """Production and development use the same unbranded firmware by default.

    Preserve existing NVRAM geometry/template; quiet boot does not imply that
    the separate, still-open S3 resume problem is fixed.
    """
    production = candidate is None
    candidate = Path(candidate).resolve() if candidate else source/'prebuilt/firmware'
    receipt = plistlib.loads((candidate/'BuildReceipt.plist').read_bytes())
    if production and receipt.get('Configuration') != 'RELEASE':
        raise RuntimeError('Production quiet firmware must be a RELEASE build; rebuild with build-guest-firmware.py')
    if (receipt.get('EDKRevision') != qemu_submodule_pin(qemu, 'roms/edk2') or
            receipt.get('GuestArchitecture') != 'x86_64' or not receipt.get('QuietBoot')):
        raise RuntimeError('Quiet guest firmware does not match the pinned source')
    code = candidate/'OVMF_CODE.fd'
    if code.stat().st_size != 3653632 or hashlib.sha256(code.read_bytes()).hexdigest() != receipt['Hashes'].get(code.name):
        raise RuntimeError('Quiet guest firmware geometry/checksum mismatch')
    return code, receipt


def registration_kext(source, destination):
    """Use our already-vendored tiny driver; no KDK/download on UI builders."""
    archive=source/'prebuilt/catalina-gl/catalina-gl.tar.gz'
    prefix='payload/Library/Extensions/PVGOpenGLProbe.kext/'
    destination.mkdir(parents=True,exist_ok=False)
    with tarfile.open(archive,'r:gz') as stream:
        for member in stream:
            if not member.name.startswith(prefix):continue
            relative=Path(member.name[len(prefix):])
            if relative.is_absolute() or '..' in relative.parts or not(member.isdir() or member.isfile()):
                raise RuntimeError('Unsafe registration kext member')
            path=destination/relative
            if member.isdir():path.mkdir(parents=True,exist_ok=True)
            else:
                path.parent.mkdir(parents=True,exist_ok=True)
                with stream.extractfile(member) as data:path.write_bytes(data.read())
                path.chmod(member.mode&0o777)
    if not (destination/'Contents/MacOS/PVGOpenGLProbe').is_file():
        raise RuntimeError('GL registration executable is missing')
    return destination


def dependencies(path):
    result = []
    for line in run('/usr/bin/otool', '-arch', 'all', '-L', path).splitlines():
        if line.startswith('\t'):
            dependency = line.strip().split(' (compatibility')[0]
            if dependency not in result:
                result.append(dependency)
    return result


def rpaths(path):
    lines = run('/usr/bin/otool', '-arch', 'all', '-l', path).splitlines()
    result = []
    for i, line in enumerate(lines):
        if line.strip() == 'cmd LC_RPATH':
            result.append(lines[i+2].strip().split('path ', 1)[1].split(' (offset')[0])
    return result


def require_universal(path, minimum=(11, 0, 0), *, exact=False):
    architectures = set(run('/usr/bin/lipo', '-archs', path).split())
    if not {'arm64', 'x86_64'}.issubset(architectures):
        raise RuntimeError(f'Host runtime must contain arm64 and x86_64: {path} ({architectures})')
    require_macos_11(path, minimum, exact=exact)


def require_macos_11(path, minimum=(11, 0, 0), *, exact=False):
    """Reject stale host artifacts even when their build receipt looks current.

    The app and runtime both target macOS 11."""
    commands = run('/usr/bin/otool', '-arch', 'all', '-l', path)
    versions = re.findall(r'^\s*minos\s+(\d+(?:\.\d+)*)', commands, re.MULTILINE)
    versions += re.findall(r'cmd LC_VERSION_MIN_MACOSX\s+cmdsize \d+\s+version (\d+(?:\.\d+)*)', commands)
    parsed = [tuple(map(int, (v+'.0.0').split('.')[:3])) for v in versions]
    if exact and (not parsed or any(v != minimum for v in parsed)):
        raise RuntimeError(f'Host app must target exactly macOS {minimum[0]}.{minimum[1]}: {path}: {versions}')
    if not parsed or any(v > minimum for v in parsed):
        raise RuntimeError(f'Host binary requires newer than macOS {minimum[0]}.{minimum[1]} (or lacks minimum): {path}: {versions}')


def build_host_install_worker(source, output, signing_identity):
    """Build the same universal worker for packaging and component iterations."""
    run('xcrun','clang','-arch','arm64','-arch','x86_64','-mmacosx-version-min=11.0',
        '-O2','-fobjc-arc','-fobjc-exceptions','-Wall','-Wextra','-Werror',
        '-framework','Foundation','-framework','Security','-lsqlite3','-lz','-llzma.5','-lcompression','-larchive','-lAppleArchive',
        '-DVIM_BIGSUR_DIGEST_LIBRARY','-I',source/'vendor/xz-api',source/'tools/host-install-pbzx.c',
        source/'tools/host-install-bigsur-seal.c',source/'tools/host-install-bigsur-digest.c',
        *sorted((source/'tools/HostInstall').glob('*.m')),'-o',output)
    require_universal(output)
    run('/usr/bin/codesign','--force','--sign',signing_identity,output)


def build_host_install_cryptex_decoder(source, output, signing_identity):
    run('xcrun','clang','-arch','arm64','-arch','x86_64','-mmacosx-version-min=11.0',
        '-O2','-Wall','-Wextra','-Werror',source/'tools/host-install-cryptex.c','-o',output)
    require_universal(output)
    run('/usr/bin/codesign','--force','--sign',signing_identity,output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--app', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path, help='new .app path, preferably external scratch')
    parser.add_argument('--qemu', required=True, type=Path)
    parser.add_argument('--runtime-bin', type=Path, required=True, help='universal runtime directory from build-app-runtime.py')
    parser.add_argument('--guest-tools', type=Path, help='compiled guest tools directory; default is checked-in fast-build binaries')
    parser.add_argument('--signing-identity', help='persistent host identity; private builds always use the shared repository certificate')
    parser.add_argument('--dependencies', type=Path, help='same static dependency directory used to build this QEMU runtime')
    parser.add_argument('--configuration', choices=('Debug', 'Release'), default='Debug')
    parser.add_argument('--firmware-build', type=Path, help='explicit development candidate from build-guest-firmware.py; preserves the existing NVRAM template')
    parser.add_argument('--boot-policy-build', type=Path, help='rebuilt EFI policy components; default is verified checked-in components')
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[1]
    from build_signing import resolve_identity
    args.signing_identity = resolve_identity(source, args.signing_identity)
    app_info = plistlib.loads((args.app/'Contents/Info.plist').read_bytes())
    icon_name = app_info.get('CFBundleIconName')
    if (icon_name not in ('AppIcon', 'AppIcon26')
            or not (args.app/'Contents/Resources'/(icon_name+'.icns')).is_file()
            or any((args.app/'Contents/Resources'/name).exists() for name in ('VirtualIntelMac.icns','FolderIcon.icns'))):
        parser.error('Build the app with its Icon Composer icon and no legacy ICNS overrides before packaging.')
    runtime_build = plistlib.loads((args.runtime_bin/'BuildReceipt.plist').read_bytes())
    if not freshness.current(runtime_build, freshness.snapshot(source,'runtime',args.qemu),args.runtime_bin,
                              ('qemu-system-x86_64','qemu-img')):
        parser.error('Runtime is stale, modified, or lacks a source/toolchain fingerprint. Use build-app to rebuild it.')
    if runtime_build.get('AppDisplayMaxDimension') != 8192 or runtime_build.get('AppleANSIKeyboard') is not True:
        parser.error('Runtime predates the app display/input protocol; run build-app --rebuild-runtime once.')
    if not runtime_build.get('AudioDeviceSelection') or not runtime_build.get('DisplayScalePolicy'):
        parser.error('Runtime lacks audio-device routing or display-scale selection. Rebuild the existing runtime incrementally before packaging.')
    if not runtime_build.get('DisplayPowerEvents') or not runtime_build.get('GuestDisplayPowerEvents'):
        parser.error('Runtime lacks guest display-power events. Rebuild the universal runtime before packaging.')
    if not runtime_build.get('DirectDMG'):
        parser.error('Runtime lacks direct DMG support. Rebuild the existing runtime incrementally before packaging.')
    if not runtime_build.get('USBPassthrough'):
        parser.error('Runtime predates USB passthrough and the current audio fixes. Rebuild the universal runtime before packaging; do not pair new device UI with the old QEMU binary.')
    if not runtime_build.get('USBRedirection'):
        parser.error('Runtime lacks usb-redir for the USB-only capture helper. Rebuild the universal runtime once.')
    usb_model=subprocess.run([str(args.runtime_bin/'qemu-system-x86_64'),'-device','usb-host,help'],
                             capture_output=True,text=True,timeout=15)
    if usb_model.returncode:
        parser.error('Runtime claims USB support but does not provide usb-host. Rebuild with the pinned universal libusb dependencies.')
    guest_tools = args.guest_tools or source/'prebuilt/tools'
    if args.output.exists() or args.output.suffix != '.app':
        parser.error('output must be a new .app path; existing outputs are never overwritten')
    donor_stage = tempfile.TemporaryDirectory(prefix='vim-host-donor-')
    donor_root = Path(donor_stage.name)
    donor_hash = extract_host_inputs(source, donor_root)
    donor = donor_root/'System/Library/Frameworks/ParavirtualizedGraphics.framework'
    donor_binary = donor/'Versions/A/ParavirtualizedGraphics'
    patched_donor_binary = donor_root/'ParavirtualizedGraphics-arm64-patched'
    run(sys.executable, source/'scripts/patch-arm-pvg-intel.py', donor_binary, patched_donor_binary)
    shutil.copyfile(patched_donor_binary, donor_binary)
    donor_binary.chmod(0o755)
    donor_arches = set(run('/usr/bin/lipo', '-archs', donor_binary).split())
    if not donor_arches or not donor_arches.issubset({'arm64', 'arm64e'}):
        raise RuntimeError(f'Patched Apple Silicon PVG donor must be arm64/arm64e: {donor_arches}')
    firmware_root = donor_root/'FirmwareInputs'
    firmware_root.mkdir()
    firmware_hash = extract_host_inputs(source, firmware_root, 'app-firmware-inputs.tar.gz', 'app-firmware-SHA256SUMS')
    inputs = {
        'GuestTools/guest-image-patch': guest_tools/'guest-image-patch',
        'GuestTools/guest-status': guest_tools/'guest-status',
        'GuestTools/guest-native-installer': guest_tools/'guest-native-installer',
        'GuestTools/guest-recovery-agent': guest_tools/'guest-recovery-agent',
        'GuestTools/guest-create-account': guest_tools/'guest-create-account',
        'GuestTools/guest-display': guest_tools/'guest-display',
        'GuestTools/guest-clipboard': guest_tools/'guest-clipboard',
        'GuestTools/guest-macho': guest_tools/'guest-macho',
        'GuestTools/guest-prepare': guest_tools/'guest-prepare',
        'GuestTools/guest-install': guest_tools/'guest-install',
        'GuestTools/guest-progress': guest_tools/'guest-progress',
        'GuestTools/codesign_allocate': guest_tools/'codesign_allocate',
        'bin/qemu-system-x86_64': args.runtime_bin/'qemu-system-x86_64',
        'bin/qemu-img': args.runtime_bin/'qemu-img',
        'Licenses/QEMU-GPL-2.0.txt': args.qemu/'COPYING',
        'Licenses/LightClick-MIT.txt': source.parent/'LICENSE',
        'Licenses/ipsw-MIT.txt': source/'vendor/licenses/ipsw-MIT.txt',
        'Donor/ParavirtualizedGraphics.framework/Versions/A/ParavirtualizedGraphics': donor/'Versions/A/ParavirtualizedGraphics',
    }
    opengl_host=runpy.run_path(str(source/'scripts/build-opengl-host.py'))['build'](source/'Build/PassthroughOpenGLHostRuntime')
    require_universal(opengl_host)
    inputs['bin/libVIMPassthroughOpenGLHost.dylib']=opengl_host
    opencl_guest=runpy.run_path(str(source/'scripts/build-opencl-guest.py'))['build'](source/'Build/PassthroughOpenCLGuestRuntime')
    inputs['PassthroughOpenCL/OpenCL']=opencl_guest/'OpenCL'
    inputs['PassthroughOpenCL/OpenCL-10.6']=opencl_guest/'OpenCL-10.6'
    video_guest=runpy.run_path(str(source/'scripts/build-video-guest.py'))['build'](source/'Build/PassthroughVideoGuestRuntime')
    inputs['PassthroughVideo/VideoToolbox']=video_guest/'VideoToolbox'
    inputs['PassthroughVideo/VideoDecodeAcceleration']=video_guest/'VideoDecodeAcceleration'
    inputs['PassthroughVideo/guest-video-relay']=video_guest/'guest-video-relay'
    inputs['PassthroughVideo/vim-gpu-overlay.sh']=source/'support/vim-gpu-overlay.sh'
    inputs['PassthroughVideo/VIMHardwareVideo.bundle/Contents/Info.plist']=video_guest/'VIMHardwareVideo.bundle/Contents/Info.plist'
    inputs['PassthroughVideo/VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo']=video_guest/'VIMHardwareVideo.bundle/Contents/MacOS/VIMHardwareVideo'
    tlsfix_guest=runpy.run_path(str(source/'scripts/build-tlsfix.py'))['build'](source/'Build/TLSFixGuestRuntime')
    inputs['TLSFix/Security']=tlsfix_guest/'Security'
    inputs['TLSFix/Security.gz']=tlsfix_guest/'Security.gz'
    inputs['TLSFix/curl-libressl']=tlsfix_guest/'curl-libressl'
    inputs['TLSFix/curl-libressl.gz']=tlsfix_guest/'curl-libressl.gz'
    inputs['TLSFix/curl-wrapper']=tlsfix_guest/'curl-wrapper'
    inputs['TLSFix/cacert.pem']=tlsfix_guest/'cacert.pem'
    inputs['TLSFix/cacert.pem.gz']=tlsfix_guest/'cacert.pem.gz'
    for classic_name in ('Security-10.5', 'Security-10.5.gz', 'Security-10.4', 'Security-10.4.gz',
                         'curl-libressl-10.4', 'curl-libressl-10.4.gz', 'curl-wrapper-10.4'):
        if (tlsfix_guest/classic_name).is_file():
            inputs[f'TLSFix/{classic_name}']=tlsfix_guest/classic_name
    bigsur_metal_compat = guest_tools/'PVGBigSurMetalCompat.dylib' if (guest_tools/'PVGBigSurMetalCompat.dylib').is_file() else source/'prebuilt/bigsur/PVGBigSurMetalCompat.dylib'
    if bigsur_metal_compat.is_file():
        inputs['PassthroughVideo/PVGBigSurMetalCompat.dylib']=bigsur_metal_compat
    catalina_metal_compat = guest_tools/'CatalinaMetalSerializer' if (guest_tools/'CatalinaMetalSerializer').is_file() else source/'prebuilt/catalina-gl/CatalinaMetalSerializer'
    if catalina_metal_compat.is_file():
        inputs['PassthroughVideo/CatalinaMetalSerializer']=catalina_metal_compat
    mojave_metal_compat = guest_tools/'MojaveMetalSerializer' if (guest_tools/'MojaveMetalSerializer').is_file() else source/'prebuilt/mojave/MojaveMetalSerializer'
    if mojave_metal_compat.is_file():
        inputs['PassthroughVideo/MojaveMetalSerializer']=mojave_metal_compat
    mojave_prebuilt=source/'prebuilt/PassthroughOpenGL/mojave'
    inputs['PassthroughMojave/GLEngine']=mojave_prebuilt/'GuestTools/GLEngine'
    inputs['PassthroughMojave/libVIMPassthroughOpenGL.dylib']=mojave_prebuilt/'GuestTools/libVIMPassthroughOpenGL.dylib'
    inputs['PassthroughMojave/PassthroughOpenGLTransport']=mojave_prebuilt/'Kernel/PassthroughOpenGLTransport.kext/Contents/MacOS/PassthroughOpenGLTransport'
    # Existing guests get the GL renderer helper (and Catalina its completed OpenCL
    # runtime) through acceleration provisioning; install payloads reach new VMs only.
    gl_helpers = guest_tools if (guest_tools/'PVGOpenGLMetal.dylib').is_file() else source/'prebuilt/bigsur'
    inputs['PassthroughVideo/PVGOpenGLMetal-bigsur.dylib'] = gl_helpers/'PVGOpenGLMetal.dylib'
    catalina_gl = Path(tempfile.mkdtemp(prefix='vim-catalina-gl-'))
    with tarfile.open(source/'prebuilt/catalina-gl/catalina-gl.tar.gz', 'r:gz') as archive:
        for leaf, name in (('System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/PVGOpenGLMetal.dylib', 'PVGOpenGLMetal-catalina.dylib'),
                           ('System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3902/Libraries/lib/clang/902.14/lib/darwin/libopencl_rt_osx_air2.2.a', 'libopencl_rt_osx_air2.2.a')):
            (catalina_gl/name).write_bytes(archive.extractfile('payload/'+leaf).read())
            inputs['PassthroughVideo/'+name] = catalina_gl/name
    # Existing Mojave and Catalina guests get the rebuilt IOSurface ABI driver
    # through acceleration provisioning; the install payloads only reach new VMs.
    iosurface_root = guest_tools/'IOSurfaceABI' if (guest_tools/'IOSurfaceABI').is_dir() else source/'prebuilt/iosurface'
    for guest in ('mojave', 'catalina'):
        kext = iosurface_root/guest/'PVGIOSurfaceABI.kext/Contents'
        for leaf in ('MacOS/PVGIOSurfaceABI', 'Info.plist', '_CodeSignature/CodeResources'):
            inputs[f'IOSurfaceABI/{guest}/{leaf}'] = kext/leaf
    opengl_guests={guest:source/'prebuilt/PassthroughOpenGL'/guest/'GuestTools'
                   for guest in ('highsierra','sierra','elcapitan','yosemite','mavericks','mountainlion','lion','snowleopard','leopard')}
    verify_opengl=runpy.run_path(str(source/'scripts/package-opengl-guest-support.py'))['verify']
    opengl_support={guest:verify_opengl(path,source) for guest,path in opengl_guests.items()}
    runpy.run_path(str(source/'scripts/build-snowleopard-samba.py'))['verify'](opengl_guests['snowleopard'])
    native_smb=runpy.run_path(str(source/'scripts/build-native-smb.py'))['verify']
    for guest in ('lion','yosemite','elcapitan','sierra'):
        native_smb(opengl_guests[guest],guest)
    if not (opengl_guests['snowleopard']/'opengl-file-sharing').is_file():
        raise RuntimeError('Snow Leopard File Sharing repair tool is missing')
    tiger_native=source/'prebuilt/PassthroughOpenGL/tiger'
    tiger_support=runpy.run_path(str(source/'scripts/package-tiger-guest-support.py'))['verify'](tiger_native,source)
    derived_firmware = runpy.run_path(str(source/'scripts/build-unified-efi.py'))['DERIVED_PROFILES']
    for guest in ('mojave', 'catalina', 'bigsur', *derived_firmware):
        for leaf in ['CODE.fd','VARS.fd']:
            inputs[f'Firmware/{guest}/{leaf}'] = firmware_root/leaf
        if guest not in derived_firmware:
            inputs[f'Firmware/{guest}/BOOT.img'] = firmware_root/guest/'BOOT.img'
    firmware_code, firmware_candidate = quiet_firmware(source, args.qemu, args.firmware_build)
    for guest in ('mojave', 'catalina', 'bigsur', *derived_firmware):
        inputs[f'Firmware/{guest}/CODE.fd'] = firmware_code
    for path in [args.app/'Contents/MacOS/Virtual Intel Mac', args.qemu/'pc-bios', *inputs.values()]:
        if not path.exists():
            parser.error(f'missing input: {path}')
    require_universal(args.app/'Contents/MacOS/Virtual Intel Mac', (11, 0, 0), exact=True)
    for path in [inputs['bin/qemu-system-x86_64'], inputs['bin/qemu-img']]:
        require_universal(path)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(args.app, args.output, symlinks=True)
    runtime = args.output/'Contents/Resources/Runtime'
    if runtime.exists():
        raise RuntimeError('input app already contains a runtime; build a clean input app')
    runtime.mkdir()
    stage_dependency_licenses(source, runtime)
    host_install = runtime/'HostInstall'
    host_install.mkdir()
    with tempfile.TemporaryDirectory(prefix='vim-host-prelink-') as prelink_dir:
        run(sys.executable, source/'scripts/build-host-prelink.py', '--output', prelink_dir)
        host_prelink = host_install/'host-prelink'
        shutil.copyfile(Path(prelink_dir)/'host-prelink', host_prelink)
        host_prelink.chmod(0o755)
    require_universal(host_prelink)
    run('/usr/bin/codesign','--force','--sign',args.signing_identity,host_prelink)
    shutil.copyfile(source/'vendor/source/kxld-prelink/APPLE_LICENSE',host_install/'KXLD-APPLE_LICENSE')
    shutil.copyfile(source/'vendor/source/oskext-prelink/APPLE_LICENSE',host_install/'OSKext-APPLE_LICENSE')
    shutil.copyfile(source/'vendor/source/oskext-prelink/lzvn/LICENSE',host_install/'LZFSE-LICENSE')
    install_worker = host_install/'install-worker'
    build_host_install_worker(source, install_worker, args.signing_identity)
    build_host_install_cryptex_decoder(source, host_install/'cryptex-decoder', args.signing_identity)
    vendor = source/'vendor/source'
    for prefix,license_name in (('leopard','Leopard'),('snow-leopard','Snow-Leopard'),('lion','Lion'),
                                ('mountainlion','Mountain-Lion'),('mavericks','Mavericks'),
                                ('yosemite','Yosemite'),('elcapitan','El-Capitan')):
        dyld = vendor/f'dyld-{prefix}-cache'
        cache_tool = host_install/f'{prefix}-cache'
        run('xcrun','clang++','-std=c++17','-arch','arm64','-arch','x86_64','-mmacosx-version-min=11.0',
            '-O2','-Wno-vla-extension','-Wno-cpp','-Wno-deprecated-declarations','-Wno-null-conversion',
            '-Wno-nontrivial-memcall','-I',vendor/'dyld-host-compat','-I',dyld/'compat',
            '-I',vendor/'dyld-leopard-cache/compat',
            dyld/'launch-cache/update_dyld_shared_cache.cpp','-o',cache_tool)
        require_universal(cache_tool)
        run('/usr/bin/codesign','--force','--sign',args.signing_identity,cache_tool)
        shutil.copyfile(dyld/'APPLE_LICENSE',host_install/f'{license_name}-dyld-APPLE_LICENSE')
    dyld = vendor/'dyld-sierra-cache'
    interlinked = dyld/'interlinked-dylibs'
    cache_tool = host_install/'sierra-cache'
    run('xcrun','clang++','-std=c++17','-arch','arm64','-arch','x86_64','-mmacosx-version-min=11.0',
        '-O2','-fobjc-arc','-Werror=return-type','-Wno-vla-extension','-Wno-deprecated-declarations',
        '-Wno-null-conversion','-Wno-nontrivial-memcall','-I',dyld/'compat','-I',dyld/'launch-cache',
        *sorted(interlinked.glob('*.cpp')), *sorted(interlinked.glob('*.mm')),
        dyld/'launch-cache/dsc_iterator.cpp','-framework','Foundation','-o',cache_tool)
    require_universal(cache_tool)
    run('/usr/bin/codesign','--force','--sign',args.signing_identity,cache_tool)
    shutil.copyfile(dyld/'APPLE_LICENSE',host_install/'Sierra-dyld-APPLE_LICENSE')
    for prefix,license_name in (('highsierra','High-Sierra'),('mojave','Mojave'),('catalina','Catalina')):
        dyld = vendor/f'dyld-{prefix}-cache'
        dyld3 = dyld/'dyld3'
        cache_tool = host_install/f'{prefix}-cache'
        run('xcrun','clang++','-std=c++17','-arch','arm64','-arch','x86_64','-mmacosx-version-min=11.0',
            '-O2','-fblocks','-DBUILDING_CACHE_BUILDER=1',
            *(['-DBUILDING_UPDATE_OTHER_DYLD_CACHE_BUILDER=1'] if prefix=='catalina' else []),
            '-Werror=return-type','-Wno-vla-extension',
            '-Wno-deprecated-declarations','-Wno-nontrivial-memcall','-I',dyld3,'-I',dyld3/'shared-cache',
            '-I',dyld/'include','-I',vendor/'dyld-host-compat',
            *sorted(dyld3.glob('*.cpp')), *sorted((dyld3/'shared-cache').glob('*.cpp')),
            '-framework','CoreFoundation','-o',cache_tool)
        require_universal(cache_tool)
        run('/usr/bin/codesign','--force','--sign',args.signing_identity,cache_tool)
        shutil.copyfile(dyld/'APPLE_LICENSE',host_install/f'{license_name}-dyld-APPLE_LICENSE')
    shutil.copyfile(source/'tools/HostInstall/SupportedGuests.plist',host_install/'SupportedGuests.plist')
    # Host and guest preparation share source, but the guest executables
    # target the old Intel OS and its allocator. Keep the host variants
    # separate and universal; never copy them onto the guest.
    graphics_tools = host_install/'GraphicsTools'
    run(source/'scripts/build-host-pvg-prepare', graphics_tools, '--graphics-only')
    for tool in sorted(graphics_tools.iterdir()):
        if tool.name.startswith('._') or not tool.is_file():
            continue
        require_universal(tool)
        if tool.name != 'codesign_allocate':
            run('/usr/bin/codesign','--force','--sign',args.signing_identity,tool)
        else:
            # System codesign requires Apple's allocator signature, not ours.
            run('/usr/bin/codesign','--verify','--strict',tool)
    shutil.copyfile(source/'vendor/host-codesign/APPLE_LICENSE',host_install/'HostCodesign-APPLE_LICENSE')
    shutil.copyfile(source/'support/install-targets-mojave.txt',host_install/'InstallTargets-mojave.txt')
    shutil.copyfile(source/'support/install-targets.txt',host_install/'InstallTargets-catalina.txt')
    shutil.copyfile(source/'support/install-targets-bigsur.txt',host_install/'InstallTargets-bigsur.txt')
    for guest,path in opengl_guests.items():
        shutil.copytree(path,runtime/'OpenGLGuests'/guest,ignore=shutil.ignore_patterns('.DS_Store'))
        run(sys.executable,source/'scripts/build-opengl-firmware.py','--guest',guest,'--output',runtime/'Firmware'/guest,'--code',firmware_code)
    mavericks_smb = runtime/'OpenGLGuests/mavericks/mavericks-smb-compat'
    run('xcrun','clang','-arch','x86_64','-mmacosx-version-min=10.9','-O2','-Wall','-Wextra','-Werror',
        source/'tools/mavericks-smb-compat.c','-o',mavericks_smb)
    run('/usr/bin/codesign','--force','--sign','-','--digest-algorithm=sha1,sha256',mavericks_smb)
    run('/usr/bin/codesign','--verify','--strict',mavericks_smb)
    # Keep Darwin8's distinct control/graphics ABIs inside the same per-guest
    # namespace as the later OpenGL payloads.
    runpy.run_path(str(source/'scripts/package-tiger-guest-support.py'))['publish_runtime'](
        tiger_native,runtime/'OpenGLGuests/tiger',source)
    # Tiger's i386 profile has its own measured drivers. The boot loader
    # suppresses this pair on the installation DVD itself, then enables it
    # on the installed system. Installer-only firmware would leave every
    # freshly installed guest without its native framebuffer/accelerator.
    run(sys.executable,source/'scripts/build-tiger-installer-firmware.py',
        '--firmware',runtime/'Firmware/leopard','--graphics-kernel',tiger_native/'Kernel',
        '--output',runtime/'Firmware/tiger')
    guest_payload_recipe = runpy.run_path(str(source/'scripts/package-app-guest-payloads.py'))
    surface_helper = guest_tools/'PVGGLIOKit.dylib'
    bigsur_helpers=guest_tools if (guest_tools/'PVGBigSurMetalCompat.dylib').is_file() and (guest_tools/'PVGOpenGLMetal.dylib').is_file() else source/'prebuilt/bigsur'
    guest_payload_receipt = guest_payload_recipe['build'](
        source, runtime/'GuestPayloads', surface_helper if surface_helper.is_file() else None, bigsur_helpers,
        guest_tools/'IOSurfaceABI' if (guest_tools/'IOSurfaceABI').is_dir() else None)
    # NSBundle-based shader lookup requires the framework structure/resources,
    # not just a relocatable Mach-O image.
    shutil.copytree(donor, runtime/'Donor/ParavirtualizedGraphics.framework', symlinks=True)
    # The donor's own shaders are Metal 4.0, which macOS 15 cannot load, and
    # device creation then fails. Ship the equivalent Metal 3.1 build instead;
    # the donor framework is re-sealed below.
    shutil.copyfile(source/'prebuilt/pvg-donor/default.metallib',
                    runtime/'Donor/ParavirtualizedGraphics.framework/Versions/A/Resources/default.metallib')
    queue = []
    for relative, original in inputs.items():
        # BOOT.img is only a build input. The app boots the generated GPT ESP,
        # never this unwrapped FAT image. Keep provenance in the vendor archive,
        # not three additional 64 MiB copies in every installed app.
        if relative.startswith('Firmware/') and relative.endswith('/BOOT.img'):
            continue
        dest = runtime/relative
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(original, dest)
        dest.chmod(original.stat().st_mode & 0o777)
        if relative.startswith(('bin/', 'Donor/', 'GuestTools/')):
            queue.append((original.resolve(), dest))
    # This app always emulates an Intel PC, including on ARM hosts. Do not ship
    # firmware for SPARC, POWER, s390, RISC-V, etc., or QEMU's alternative UEFI
    # builds when our own pflash firmware is selected explicitly.
    bios = runtime/'pc-bios'
    bios.mkdir()
    bios_inputs = args.qemu/'pc-bios'
    selected = set()
    for pattern in ('*.rom', 'bios*.bin', 'vgabios*.bin', 'kvmvapic.bin',
                    'linuxboot*.bin', 'multiboot*.bin', 'pvh.bin'):
        selected.update(p for p in bios_inputs.glob(pattern) if p.is_file())
    required_bios = {'vgabios-stdvga.bin', 'kvmvapic.bin', 'efi-e1000.rom'}
    if not required_bios.issubset({p.name for p in selected}):
        raise RuntimeError('Required PC firmware is missing from QEMU')
    for original in sorted(selected):
        shutil.copyfile(original, bios/original.name)
    boot_policy=args.boot_policy_build or source/'prebuilt/firmware/BootPolicy'
    boot_policy_receipt=plistlib.loads((boot_policy/'BuildReceipt.plist').read_bytes())
    derived = runpy.run_path(str(source/'scripts/build-unified-efi.py'))['DERIVED_PROFILES']
    for guest in ('mojave', 'catalina', 'bigsur', *derived):
        firmware = runtime/'Firmware'/guest
        base, product = derived.get(guest, (guest, None))
        options=['--quiet','--runtime-policy',boot_policy]
        if 'bigsur' in (guest, base):options+=['--bigsur-gl-registration',boot_policy/'PVGOpenGLProbe.kext']
        if product:options+=['--product',product]
        run(sys.executable, source/'scripts/make-efi-disk.py',
            inputs[f'Firmware/{base}/BOOT.img'], firmware/'EFI.img', *options)
    from firmware_layout import share_identical_code
    saved_firmware = share_identical_code(runtime/'Firmware')
    print(f'Shared identical read-only firmware code: {saved_firmware} bytes saved', flush=True)
    selector = runpy.run_path(str(source/'scripts/build-firmware-selector.py'))['build'](
        donor_root/'VIMFirmwareSelector.efi')
    unified_recipe = runpy.run_path(str(source/'scripts/build-unified-efi.py'))
    shared_efi = runtime/'Firmware/Common/EFI.img'
    unified_firmware = unified_recipe['build'](runtime/'Firmware', selector, shared_efi)
    shared_efi_digest = hashlib.sha256(shared_efi.read_bytes()).hexdigest()
    firmware_records = {guest:plistlib.loads((runtime/'Firmware'/guest/'BuildReceipt.plist').read_bytes())
                        for guest in (*opengl_guests, 'tiger')}
    # The new shared image has already been read back against every input
    # profile. Runtime lookup uses Common directly, with no per-OS aliases.
    # Build receipts are retained in Packaging.plist for release verification,
    # not redundant per-OS runtime files. Never mutate a running app/user VM.
    for guest in unified_recipe['PROFILES']:
        image = runtime/'Firmware'/guest/'EFI.img'
        image.unlink()
        (image.parent/'BuildReceipt.plist').unlink(missing_ok=True)
    # Resolve the actual linked closure, not a manually curated Homebrew list.
    # Only system paths may remain external. Unresolved rpaths fail packaging.
    copied = {}
    binaries = []
    while queue:
        original, dest = queue.pop(0)
        binaries.append(dest)
        for dependency in dependencies(original):
            if original==opengl_host.resolve() and dependency=='@rpath/libVIMPassthroughOpenGLHost.dylib':
                continue # LC_ID_DYLIB, not a dependency on another file
            if dependency.startswith(('/System/Library/', '/usr/lib/')):
                continue
            expanded = dependency.replace('@loader_path', str(original.parent))
            if dependency.startswith('@rpath/'):
                candidates = [Path(p.replace('@loader_path', str(original.parent)))/dependency[7:] for p in rpaths(original)]
                expanded = next((str(p) for p in candidates if p.is_file()), '')
            dep = Path(expanded)
            if not dep.is_absolute() or not dep.is_file():
                raise RuntimeError(f'unresolved dependency {dependency} in {original}')
            dep = dep.resolve()
            target = runtime/'lib'/dep.name
            if target.name in copied and copied[target.name] != dep:
                raise RuntimeError(f'dylib name collision: {dep} and {copied[target.name]}')
            if target.name not in copied:
                copied[target.name] = dep
                target.parent.mkdir(exist_ok=True)
                shutil.copyfile(dep, target)
                target.chmod(0o755)
                queue.append((dep, target))
            replacement = '@loader_path/' + os.path.relpath(target, dest.parent)
            run('/usr/bin/install_name_tool', '-change', dependency, replacement, dest)
        if dest.parent.name == 'lib' or dest.name=='libVIMPassthroughOpenGLHost.dylib':
            run('/usr/bin/install_name_tool', '-id', '@loader_path/'+dest.name, dest)
            require_universal(dest)
    # Dylib IDs are not dependencies, but setting them also removes build paths.
    for binary in binaries:
        for attr in ('com.apple.FinderInfo', 'com.apple.ResourceFork'):
            if subprocess.run(['/usr/bin/xattr', '-p', attr, str(binary)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
                run('/usr/bin/xattr', '-d', attr, binary)
        if binary == runtime/'GuestTools/codesign_allocate':
            # The guest's codesign requires an Apple-signed allocator. An ad-hoc
            # signature verifies on its own, but fails that caller requirement.
            # This tool links only libSystem: preserve its exact vendor bytes.
            if binary.read_bytes() != (guest_tools/'codesign_allocate').read_bytes():
                raise RuntimeError('The Apple guest signing allocator was modified')
            run('/usr/bin/codesign', '--verify', '--strict', binary)
        else:
            # TCC and helper trust depend on the host identity surviving every
            # rebuild. Guest executables intentionally retain guest signing.
            host_binary = binary.parent in (runtime/'bin', runtime/'lib')
            command = ['/usr/bin/codesign', '--force', '--sign', args.signing_identity if host_binary else '-']
            if binary == runtime/'bin/qemu-system-x86_64':
                command += ['--entitlements', str(args.qemu/'accel/hvf/entitlements.plist')]
            run(*command, binary)
        remaining = [p for p in dependencies(binary) if not p.startswith(('/System/Library/', '/usr/lib/', '@loader_path/'))]
        if remaining:
            raise RuntimeError(f'non-portable dependencies in {binary}: {remaining}')
    # One baseline runtime: no restricted TSO entitlement or launch-time probe.
    run('/usr/bin/codesign', '--force', '--sign', '-', runtime/'Donor/ParavirtualizedGraphics.framework')
    for guest in ('mojave', 'catalina', 'bigsur', *derived_firmware):
        shutil.copyfile(source/'VirtualIntelMac/Assets.xcassets'/f'{guest}Icon.imageset/art.png',
                        runtime/'GuestTools'/f'{guest}-support-icon.png')
    support_media = runpy.run_path(str(source/'scripts/package-guest-support-media.py'))['build'](
        runtime/'GuestPayloads', runtime/'GuestTools')
    receipt = {'FormatVersion': 2, 'HostArchitectures': ['arm64', 'x86_64'],
               'AppConfiguration': args.configuration,
               'MinimumAppVersion': LAUNCH_MINIMUM, 'MinimumAppBinaryVersion': BINARY_MINIMUM,
               'MinimumRuntimeVersion': BINARY_MINIMUM,
               'QEMUCheckoutRevision': run('git','-C',args.qemu,'rev-parse','HEAD:./'),
               'QEMUBinaryVersion': run(runtime/'bin/qemu-system-x86_64', '--version'),
               'DevelopmentAdHocSigned': args.signing_identity == '-', 'HostSigningIdentity': args.signing_identity, 'StockHostValidated': False,
               'HostDonorArchiveSHA256': donor_hash,
               'FirmwareArchiveSHA256': firmware_hash,
               'RuntimeBootPolicy':boot_policy_receipt,
               'UnifiedEFI':unified_firmware,
               'EFIImages':{guest:shared_efi_digest
                            for guest in ('mojave','catalina','bigsur',*derived_firmware)},
               'GuestPayloads': guest_payload_receipt,
               'GuestSupportMedia': support_media,
               'NativeInstallerGuests':{'tiger':firmware_records['tiger']},
               'TigerGuestSupport':tiger_support,
               'OpenGLGuests':{guest:{'GuestSupport':opengl_support[guest],
                   'HostExecutorInputSHA256':hashlib.sha256(opengl_host.read_bytes()).hexdigest(),
                   'HostExecutorPackagedSHA256':hashlib.sha256((runtime/'bin/libVIMPassthroughOpenGLHost.dylib').read_bytes()).hexdigest(),
                   'Firmware':firmware_records[guest],
                   'EFIImageSHA256':shared_efi_digest} for guest in opengl_guests},
               'Libraries': {name: str(path) for name,path in copied.items()}}
    if firmware_candidate:
        receipt['FirmwareCandidate'] = firmware_candidate
    if args.runtime_bin:
        with (args.runtime_bin/'BuildReceipt.plist').open('rb') as stream:
            receipt['RuntimeBuild'] = plistlib.load(stream)
        # Full build commands/logs remain outside the product. Receipts in the
        # shipped app must not expose the builder's login name or disk paths.
        build = receipt['RuntimeBuild']
        build.pop('BuildDirectory', None)
        build.pop('DependencyPrefixes', None)
        build['ConfigureArguments'] = public_configure_arguments(build.get('ConfigureArguments', {}))
    receipt['USBHelper'] = runpy.run_path(str(source/'scripts/build-usb-helper.py'))['build'](
        source, args.output, args.signing_identity, dependencies=args.dependencies)
    receipt['NetworkHelper'] = runpy.run_path(str(source/'scripts/build-usb-helper.py'))['build'](
        source, args.output, args.signing_identity, dependencies=args.dependencies, kind='network')
    with (runtime/'Packaging.plist').open('wb') as stream:
        plistlib.dump(receipt, stream)
    apply_launch_minimum(args.output)
    run('/usr/bin/codesign', '--force', '--sign', args.signing_identity, args.output)
    run('/usr/bin/codesign', '--verify', '--deep', '--strict', args.output)
    print(f'Packaged {args.output}; {len(copied)} linked libraries. Stock-host testing remains required.')


if __name__ == '__main__':
    main()
