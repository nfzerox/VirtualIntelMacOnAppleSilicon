#!/usr/bin/env python3
"""Rebuild bundled guest tools without modifying checked-in fast-build inputs."""
import argparse
import os
from pathlib import Path
import subprocess
import shutil

TOOLS = ('guest-image-patch', 'guest-status', 'guest-macho', 'guest-prepare', 'guest-install', 'guest-progress', 'guest-display', 'guest-clipboard')

def require_metalserializer_inputs(source):
    # Catalina and Mojave (5K fix) depend on these payloads. Never ship
    # without them because an input happens to be missing on this builder.
    extracted = source/'research/dsce/Out/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/MetalSerializer'
    cache = source/'work/bigsur/System/Library/dyld/dyld_shared_cache_x86_64'
    resources = source/'work/bigsur/System/Library/PrivateFrameworks/MetalSerializer.framework/Versions/A/Resources/Info.plist'
    missing = [str(path) for path in (source/'resources/xcode/XcodeCatalina.app', source/'resources/xcode/XcodeMojave.app', resources)
               if not path.exists()]
    if not extracted.is_file() and not cache.is_file():
        missing.append(str(extracted))
    if missing:
        raise SystemExit('The MetalSerializer inputs are required. Missing: ' + ', '.join(missing))

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[1]
    args.output.mkdir(parents=True, exist_ok=False)
    for name in TOOLS:
        script = source/'scripts'/('build-'+name)
        binary = args.output/name
        subprocess.run(['/bin/zsh', str(script), str(binary)], check=True)
        architecture = subprocess.check_output(['/usr/bin/lipo', '-archs', str(binary)], text=True).strip()
        if architecture != 'x86_64':
            raise RuntimeError(f'{name}: unexpected architecture {architecture}')
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(binary)], check=True)
    for name, script in (('guest-native-installer','build-native-installer'),('guest-create-account','build-modern-account'),
                         ('guest-recovery-agent','build-recovery-agent')):
        subprocess.run(['/bin/zsh',str(source/'scripts'/script),str(args.output/name)],check=True)
    surface = args.output/'PVGGLIOKit.dylib'
    allocator = source/'vendor/guest-codesign/codesign_allocate'
    shutil.copyfile(allocator, args.output/'codesign_allocate')
    (args.output/'codesign_allocate').chmod(0o755)
    subprocess.run(['/bin/zsh', str(source/'scripts/build-mojave-surface-helper'), str(surface)], check=True)
    for name, script, extra in (
            ('PVGBigSurMetalCompat.dylib', 'build-bigsur-metal-compat', []),
            ('PVGOpenGLMetal.dylib', 'build-opengl-metal-probe', ['--bigsur'])):
        binary=args.output/name
        subprocess.run(['/bin/zsh', str(source/'scripts'/script), str(binary), *extra], check=True)
        subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(binary)], check=True)
    cat_ms_dir = args.output / '.catalina-metalserializer-build'
    require_metalserializer_inputs(source)
    subprocess.run(['/bin/sh', str(source/'scripts/build-metalserializer'), str(cat_ms_dir)], check=True)
    cat_ms = args.output / 'CatalinaMetalSerializer'
    shutil.copyfile(cat_ms_dir / 'MetalSerializer.framework/Versions/A/MetalSerializer', cat_ms)
    cat_ms.chmod(0o755)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(cat_ms)], check=True)
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(cat_ms)], check=True)
    shutil.rmtree(cat_ms_dir)
    moj_ms_dir = args.output / '.mojave-metalserializer-build'
    env = dict(os.environ, PVG_TARGET_OS='10.14', PVG_EXPERIMENTAL_LEGACY_AIR='1')
    subprocess.run(['/bin/sh', str(source/'scripts/build-metalserializer'), str(moj_ms_dir)], env=env, check=True)
    moj_ms = args.output / 'MojaveMetalSerializer'
    shutil.copyfile(moj_ms_dir / 'MetalSerializer.framework/Versions/A/MetalSerializer', moj_ms)
    moj_ms.chmod(0o755)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', str(moj_ms)], check=True)
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(moj_ms)], check=True)
    shutil.rmtree(moj_ms_dir)
    print(f'Built all guest tools: {args.output}')

if __name__ == '__main__':
    main()
