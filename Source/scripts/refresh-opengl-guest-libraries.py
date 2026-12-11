#!/usr/bin/env python3
"""Rebuild shipping OpenGL pairs and pre-Metal 2D companions from shared source.

Publishing refreshes the owned GL libraries and the installers that record
their support revision. Ordinary app builds consume the checked-in payloads
and do not need historical SDKs.
"""
import argparse
import fcntl
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


GUESTS = ('tiger', 'leopard', 'snowleopard', 'lion', 'mountainlion',
          'mavericks', 'yosemite', 'elcapitan', 'sierra', 'highsierra', 'mojave')
LIBRARIES = ('GLEngine', 'libVIMPassthroughOpenGL.dylib',
             'VMsvga2GA.plugin/Contents/MacOS/VMsvga2GA')


def libraries(guest):
    # Mojave retains PVG Metal and its existing selector/transport. Refresh
    # its GL pair without installing a pre-Metal display accelerator.
    return LIBRARIES[:2] if guest == 'mojave' else LIBRARIES


def verify_libraries(stage, guest):
    for relative in libraries(guest):
        binary = stage/relative
        arches = ['i386'] if guest == 'tiger' else ['x86_64', 'i386']
        for arch in arches:
            subprocess.run(['lipo', binary, '-verify_arch', arch], check=True)
        if guest != 'tiger':
            signature = ['codesign', '--verify', '--strict']
            if relative.startswith('VMsvga2GA.plugin/'):
                # Match package-opengl-guest-support: verify the Mach-O without
                # demanding an unshipped bundle resource envelope.
                signature.append('--ignore-resources')
            subprocess.run([*signature, binary], check=True)


def publish(root, directory, guests, environment=None):
    # Validate all selected stages before replacing any checked-in library.
    for guest in guests:
        verify_libraries(directory/'Libraries'/guest, guest)
    header = root/'tools/opengl-support-revision.h'
    original = header.read_text()
    revisions = re.compile(r'(\[guest isEqualToString:@"([a-z]+)"\]\)return )(\d+)(;)')
    entries = revisions.findall(original)
    if sorted(guest for _, guest, _, _ in entries) != sorted(GUESTS):
        raise ValueError('Expected one graphics support revision per shipped guest')
    revision = max(int(value) for _, _, value, _ in entries) + 1
    updated = revisions.sub(
        lambda match: f'{match[1]}{revision}{match[4]}' if match[2] in guests else match[0],
        original)
    with tempfile.TemporaryDirectory(prefix='vim-opengl-publish-') as temporary:
        stage = Path(temporary)
        candidate_header = stage/header.name
        candidate_header.write_text(updated)
        controls = stage/'Controls'
        # The modern bootstrap serves every Lion–High Sierra guest, so
        # refresh those copies together even for a single guest revision bump.
        modern = set(GUESTS[3:-1])
        installers = set(guests)-{'mojave'}
        if installers & modern:
            installers |= modern
        installer_families = {guest: 'modern' if guest in modern else guest for guest in installers}
        if installer_families:
            command = [sys.executable, root/'scripts/refresh-opengl-graphics-controls.py',
                       '--output', controls, '--support-revision-header', candidate_header]
            for family in sorted(set(installer_families.values())):
                command.extend(('--family', family))
            subprocess.run(command, check=True, env=environment)
        targets = {}
        for guest in guests:
            for relative in libraries(guest):
                targets[guest, relative] = directory/'Libraries'/guest/relative
        for guest, family in sorted(installer_families.items()):
            name = 'opengl-tiger-graphics' if family == 'tiger' else 'opengl-install-bootstrap'
            targets[guest, name] = controls/family/name
        with header.open('r+') as revision_file:
            fcntl.flock(revision_file, fcntl.LOCK_EX)
            if revision_file.read() != original:
                raise RuntimeError('Graphics support revisions changed during the candidate build')
            replacements = []
            for (guest, relative), source in targets.items():
                destination = root/'prebuilt/PassthroughOpenGL'/guest/'GuestTools'/relative
                backup = stage/f'Backup-{len(replacements)}'
                shutil.copy2(destination, backup)
                replacements.append((source, destination, backup))
            try:
                for source, destination, _ in replacements:
                    shutil.copy2(source, destination)
                    destination.chmod(0o755)
                revision_file.seek(0)
                revision_file.write(updated)
                revision_file.truncate()
                revision_file.flush()
            except BaseException:
                for _, destination, backup in replacements:
                    shutil.copy2(backup, destination)
                revision_file.seek(0)
                revision_file.write(original)
                revision_file.truncate()
                raise
    print(f'Published graphics support revision {revision} for: '+', '.join(guests))


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument('--output', type=Path,
                        help='New build directory; per-guest logs and staged libraries go here')
    destination.add_argument('--publish-from', type=Path,
                             help='Publish existing library candidates and rebuild matching installers')
    parser.add_argument('--guest', action='append', choices=GUESTS,
                        help='Repeat to rebuild a subset; default: Tiger through Mojave')
    parser.add_argument('--cc', type=Path, default=os.environ.get('VIM_OPENGL_CC',
        root/'resources/xcode/XcodeMojave.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'))
    parser.add_argument('--sdk', type=Path, default=os.environ.get('VIM_OPENGL_SDK',
                        root/'resources/sdk/MacOSX10.9.sdk'), help='Canonical 10.9 compile/wire SDK')
    for name, description in (
        ('tiger-sdk', 'Genuine 10.4u link SDK'),
        ('tiger-ld', 'Xcode 3.2.6 period linker (x86_64-hosted)'),
        ('leopard-sdk', '10.5 SDK: audited 759-slot Tiger / 757-slot Leopard layout'),
        ('snowleopard-sdk', '10.6 SDK: audited 764-slot layout'),
        ('mountainlion-sdk', '10.8 SDK: audited 972-slot layout')):
        parser.add_argument('--'+name, type=Path,
                            default=os.environ.get('VIM_OPENGL_'+name.replace('-', '_').upper()),
                            help=description)
    parser.add_argument('--publish', action='store_true',
                        help='Publish the verified libraries and installers at a new support revision')
    args = parser.parse_args()
    selected = [name for name in GUESTS if not args.guest or name in args.guest]
    installer_env = os.environ.copy()
    for name in ('cc', 'sdk', 'tiger_sdk', 'tiger_ld', 'leopard_sdk', 'snowleopard_sdk'):
        path = getattr(args, name)
        if path:
            installer_env['VIM_OPENGL_'+name.upper()] = str(path.resolve())
    if args.publish_from:
        if args.publish:
            parser.error('--publish-from already selects publication')
        publish(root, args.publish_from.resolve(), selected, installer_env)
        return
    needed = {'cc', 'sdk'}
    if 'tiger' in selected:
        needed.update(('tiger_sdk', 'tiger_ld', 'leopard_sdk'))
    for name in ('leopard', 'snowleopard', 'mountainlion'):
        if name in selected:
            needed.add(name+'_sdk')
    # Check all selected inputs before spending time on the first compilation.
    for name in sorted(needed):
        path = getattr(args, name)
        if not path or not path.exists():
            parser.error('Supply an existing --'+name.replace('_', '-')+' input')
    if args.output.exists():
        parser.error('--output must be a new directory')
    for name in ('cc', 'tiger_ld'):
        if name in needed and not os.access(getattr(args, name), os.X_OK):
            parser.error('--'+name.replace('_', '-')+' must be executable')
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    env = os.environ.copy()
    # A release refresh must not accidentally inherit profiling/diagnostic builds.
    env.pop('VIM_PASSTHROUGH_OPENGL_CLIENT_PROFILE', None)
    env.pop('VIM_ROSETTA_RECOVERY_DIAGNOSTICS', None)
    env.update(VIM_OPENGL_CC=str(args.cc.resolve()),
               VIM_OPENGL_CXX=str(args.cc.resolve())+'++',
               VIM_OPENGL_SDK=str(args.sdk.resolve()),
               VIM_OPENGL_WIRE_SDK=str(args.sdk.resolve()))

    for guest in selected:
        build = args.output/'Builds'/guest
        log_path = args.output/(guest+'.log')
        print('Building '+guest+'; log: '+str(log_path), flush=True)
        with log_path.open('w') as log:
            if guest == 'tiger':
                command = [sys.executable, root/'scripts/build-tiger-opengl.py',
                           '--sdk', args.tiger_sdk.resolve(), '--canonical-sdk', args.sdk.resolve(),
                           '--dispatch-sdk', args.leopard_sdk.resolve(), '--runtime-dispatch-count', '759',
                           '--cc', args.cc.resolve(), '--ld', args.tiger_ld.resolve(), '--output', build]
                subprocess.run(list(map(str, command)), env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
                ga = build/LIBRARIES[2]
            else:
                dispatch = getattr(args, guest+'_sdk', None) if guest in (
                    'leopard', 'snowleopard', 'mountainlion') else args.sdk
                target_env = dict(env, VIM_OPENGL_MIN_VERSION='10.'+str(4+GUESTS.index(guest)),
                                  VIM_OPENGL_DISPATCH_SDK=str(dispatch.resolve()),
                                  VIM_GUEST_GL_PAIR_BUILD=str(build),
                                  VIM_PASSTHROUGH_OPENGL_BUILD=str(build))
                recipes=('build-opengl-guest-gl-pair',) if guest=='mojave' else ('build-opengl-guest-gl-pair', 'build-opengl-ga')
                for recipe in recipes:
                    subprocess.run([root/'scripts'/recipe], env=target_env,
                                   stdout=log, stderr=subprocess.STDOUT, check=True)
                ga = None if guest=='mojave' else build/'GA/VMsvga2GA'
        stage = args.output/'Libraries'/guest
        for relative, source in zip(libraries(guest), (build/'GLEngine', build/'libVIMPassthroughOpenGL.dylib', ga)):
            destination = stage/relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
            destination.chmod(0o755)
        verify_libraries(stage, guest)
        print('Built '+guest, flush=True)
    if args.publish:
        publish(root, args.output, selected, installer_env)
    else:
        print('Candidates only; no checked-in payload or guest was modified.')


if __name__ == '__main__':
    main()
