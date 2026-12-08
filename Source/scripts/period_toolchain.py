"""The period guest toolchain: XcodeMojave's clang/ld64 and the old SDKs.

Guest OpenCL, video and TLSFix payloads need it for their i386 slices, the
split-seg v1 layout that 10.6-10.14 update_dyld_shared_cache accepts, and the
Tiger/Leopard TLSFix builds. Its tools are x86_64 only, so an Apple silicon
builder needs Rosetta. The shipped app never runs them.

There is deliberately no fallback without it: a build that silently dropped
i386 or classic slices would differ from the one that was qualified.
"""
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1]
CLANG = SOURCE/'resources/xcode/XcodeMojave.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
SDK_109 = SOURCE/'resources/sdk/MacOSX10.9.sdk'
SDK_105 = SOURCE/'resources/sdk/MacOSX10.5.sdk'
SDK_104 = SOURCE/'resources/sdk/MacOSX10.4u.sdk'


def require(*sdks):
    """Return the period clang, or stop the build with what is missing."""
    missing = [str(path) for path in (CLANG, *sdks) if not path.exists()]
    if missing:
        raise RuntimeError('The period guest toolchain is required (and Rosetta on Apple silicon). '
                           'Missing:\n  '+'\n  '.join(missing))
    return CLANG
