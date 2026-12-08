#!/usr/bin/env python3
"""Build Virtual Intel Mac's guest TLSFix runtime (Security.framework shim + cacert.pem).

Produces:
  - Security    (fat x86_64 + i386, macOS 10.6–10.14, split-seg v1 dyld_shared_cache eligible)
  - cacert.pem  (Apple System Roots trust store, vendored in TLSFix/cacert.pem)

Uses vendored LibreSSL 4.2.3 (static libssl.a + libcrypto.a, -fvisibility=hidden) and
ObscureMosquito/TLSFix architecture with zero DYLD_INSERT_LIBRARIES.
"""
import argparse
import gzip
import hashlib
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tarfile
import tempfile
import time

SOURCE = Path(__file__).resolve().parents[1]
import sys
sys.path.insert(0, str(SOURCE / "scripts"))
import period_toolchain


def patch_macho_sub_umbrella(path, old_name: bytes, new_name: bytes):
    """Rewrite LC_SUB_UMBRELLA (0x13) payload from old_name to equal-length new_name in thin 32-bit Mach-O."""
    assert len(old_name) == len(new_name)
    data = bytearray(path.read_bytes())
    magic, _, _, _, ncmds, _, _ = struct.unpack_from("<IIIIIII", data, 0)
    if magic != 0xFEEDFACE:
        raise RuntimeError(f"{path}: expected MH_MAGIC (0xfeedface), got 0x{magic:08x}")
    off = 28
    patched = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x13:  # LC_SUB_UMBRELLA
            str_off = struct.unpack_from("<I", data, off + 8)[0]
            start = off + str_off
            end = data.index(b"\x00", start, off + cmdsize)
            cur = bytes(data[start:end])
            if cur == old_name:
                data[start:end] = new_name
                patched += 1
        off += cmdsize
    if patched != 1:
        raise RuntimeError(f"{path}: expected 1 LC_SUB_UMBRELLA matching {old_name!r}, patched {patched}")
    path.write_bytes(data)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_libressl_slice(cc, sdk, arch, build_dir, jobs, min_ver="10.6", tag=None):
    """Configure and build static hidden-visibility LibreSSL 4.2.3 libssl.a + libcrypto.a."""
    key = tag or arch
    out_lib_ssl = build_dir / f"stage-{key}/usr/local/lib/libssl.a"
    out_lib_crypto = build_dir / f"stage-{key}/usr/local/lib/libcrypto.a"
    out_inc = build_dir / f"stage-{key}/usr/local/include"
    if out_lib_ssl.is_file() and out_lib_crypto.is_file() and out_inc.is_dir():
        return out_inc, out_lib_ssl, out_lib_crypto

    work = build_dir / f"work-{key}"
    stage = build_dir / f"stage-{key}"
    work.mkdir(parents=True, exist_ok=True)
    stage.mkdir(parents=True, exist_ok=True)

    env = {
        k: v for k, v in os.environ.items()
        if k not in ("CFLAGS", "CPPFLAGS", "LDFLAGS", "MACOSX_DEPLOYMENT_TARGET")
    }
    extra_ld = " -Wl,-no_uuid -lgcc_s.10.4" if min_ver == "10.4" else ""
    extra_cc = " -fno-builtin-memchr -fno-stack-protector -DNDEBUG" if min_ver == "10.4" else ""
    target_flags = f"-arch {arch} -isysroot {sdk} -mmacosx-version-min={min_ver}"
    env.update(
        CC=str(cc),
        CFLAGS=f"-O2 -fvisibility=hidden{extra_cc} {target_flags}",
        CPPFLAGS=f"-isysroot {sdk}",
        LDFLAGS=f"{target_flags}{extra_ld}",
        ac_cv_func_memset_s="no",
        ac_cv_func_timingsafe_bcmp="no",
        ac_cv_func_timingsafe_memcmp="no",
        ac_cv_func_getentropy="no",
        ac_cv_func_clock_gettime="no",
        ac_cv_func_explicit_bzero="no",
        ac_cv_func_strndup="no",
        ac_cv_func_strnlen="no",
        ac_cv_func_getline="no",
        ac_cv_func_getdelim="no",
        ac_cv_func_arc4random_buf="no",
        ac_cv_func_arc4random_uniform="no",
        ac_cv_func_memmem="no",
    )
    if not (work / "Makefile").is_file():
        # A git checkout stamps files in checkout order, so the generated
        # autotools files can look older than their inputs and make would
        # try to rerun aclocal/automake, which the builder does not have.
        # The checked-in outputs are current: restore their order.
        libressl = SOURCE / "vendor/source/libressl"
        generated = [libressl / "aclocal.m4", libressl / "configure"]
        generated += sorted(p for p in libressl.rglob("Makefile.in"))
        generated += sorted(p for p in libressl.rglob("config.h.in"))
        stamp = time.time()
        for offset, path in enumerate(generated):
            if path.is_file():
                os.utime(path, (stamp + offset * 0.001, stamp + offset * 0.001))
        cfg = [
            os.path.relpath(SOURCE / "vendor/source/libressl/configure", work),
            f"--host={arch}-apple-darwin",
            "--prefix=/usr/local",
            "--with-openssldir=/etc/ssl",
            "--disable-shared",
            "--enable-static",
            "--disable-tests",
            "--disable-nc",
            "--disable-asm",
        ]
        if min_ver == "10.4":
            cfg.append("--disable-hardening")
        subprocess.run(cfg, cwd=work, env=env, check=True)
    for part in ("include", "crypto", "ssl"):
        subprocess.run(["make", f"-j{jobs}", "-C", part], cwd=work, env=env, check=True)
        subprocess.run(["make", "-C", part, "install", f"DESTDIR={stage}"], cwd=work, env=env, check=True)
    for la in (stage / "usr/local/lib").glob("*.la"):
        la.unlink(missing_ok=True)
    return out_inc, out_lib_ssl, out_lib_crypto


def build_curl_slice(cc, sdk, arch, lssl_stage_prefix, build_dir, jobs, min_ver="10.6", tag=None):
    """Build static LibreSSL 4.2.3-backed curl binary for legacy Terminal HTTPS."""
    key = tag or arch
    out_bin = build_dir / f"work-{key}/src/curl"
    if out_bin.is_file():
        return out_bin

    tarball = SOURCE / "vendor/source/curl-8.12.1.tar.gz"
    if not tarball.is_file():
        raise RuntimeError(f"Missing vendored curl tarball: {tarball}")
    src = build_dir / "curl-8.12.1"
    if not src.is_dir():
        build_dir.mkdir(parents=True, exist_ok=True)
        with tarfile.open(tarball) as tf:
            tf.extractall(build_dir)

    work = (build_dir / f"work-{key}").resolve()
    work.mkdir(parents=True, exist_ok=True)
    lssl = lssl_stage_prefix.resolve()
    # Remove any stale .la archives so libtool links static .a directly.
    for la in (lssl / "lib").glob("*.la"):
        la.unlink(missing_ok=True)

    env = {
        k: v for k, v in os.environ.items()
        if k not in ("CFLAGS", "CPPFLAGS", "LDFLAGS", "MACOSX_DEPLOYMENT_TARGET", "PKG_CONFIG_PATH")
    }
    extra_ld = " -Wl,-no_uuid -lgcc_s.10.4" if min_ver == "10.4" else ""
    extra_cc = " -fno-stack-protector -DNDEBUG" if min_ver == "10.4" else ""
    tflags = f"-arch {arch} -isysroot {sdk} -mmacosx-version-min={min_ver}"
    env.update(
        CC=str(cc),
        CFLAGS=f"-O2{extra_cc} {tflags}",
        CPPFLAGS=f"-isysroot {sdk} -I{lssl}/include",
        LDFLAGS=f"{tflags} -L{lssl}/lib{extra_ld}",
        ac_cv_func_clock_gettime="no",
        ac_cv_func_getentropy="no",
        ac_cv_func_explicit_bzero="no",
        ac_cv_func_memset_s="no",
        ac_cv_func_strndup="no",
        ac_cv_func_strnlen="no",
        ac_cv_func_getline="no",
        ac_cv_func_getdelim="no",
        ac_cv_func_memmem="no",
        ac_cv_func_arc4random_buf="no",
        ac_cv_func_arc4random_uniform="no",
    )
    if min_ver == "10.4":
        env.update(
            ac_cv_func_fsetxattr="no",
            ac_cv_func_getifaddrs="no",
            ac_cv_func_if_nametoindex="no",
            ac_cv_func_utimensat="no",
            ac_cv_func_futimens="no",
            ac_cv_func_sendmsg="no",
            ac_cv_func_recvmsg="no",
        )
    if not (work / "Makefile").is_file():
        subprocess.run([
            str((src / "configure").resolve()),
            f"--host={arch}-apple-darwin",
            "--disable-shared", "--enable-static",
            f"--with-openssl={lssl}",
            "--with-ca-bundle=/System/Library/Frameworks/Security.framework/Versions/A/Resources/VIMTLSFixCA.pem",
            "--without-libpsl", "--without-libidn2", "--without-brotli", "--without-zstd",
            "--without-nghttp2", "--without-nghttp3", "--without-ngtcp2", "--without-librtmp",
            "--without-libssh2", "--without-libssh", "--without-gssapi", "--without-ldap-lib",
            "--disable-ldap", "--disable-ldaps", "--disable-rtsp", "--disable-dict",
            "--disable-telnet", "--disable-tftp", "--disable-pop3", "--disable-imap",
            "--disable-smb", "--disable-smtp", "--disable-gopher", "--disable-mqtt",
            "--disable-manual", "--disable-docs", "--disable-ntlm", "--disable-unix-sockets",
            "--disable-ares",
        ], cwd=work, env=env, check=True)
    subprocess.run(["make", f"-j{jobs}", "-C", "lib"], cwd=work, env=env, check=True)
    subprocess.run(["make", f"-j{jobs}", "-C", "src"], cwd=work, env=env, check=True)
    return out_bin


def build(output, jobs=8):
    tls_dir = SOURCE / "TLSFix"
    inputs = {
        p.relative_to(SOURCE).as_posix(): sha(p)
        for p in sorted(tls_dir.iterdir())
        if p.is_file() and p.name != ".DS_Store"
    }
    inputs[Path(__file__).resolve().relative_to(SOURCE).as_posix()] = sha(Path(__file__).resolve())
    ver_file = SOURCE / "vendor/source/libressl/VERSION"
    if ver_file.is_file():
        inputs["vendor/source/libressl/VERSION"] = sha(ver_file)

    sdk_109, sdk_105, sdk_104 = period_toolchain.SDK_109, period_toolchain.SDK_105, period_toolchain.SDK_104
    moj_cc = period_toolchain.require(sdk_109, sdk_105, sdk_104)
    has_mojave = has_classic = True  # Kept in the input fingerprint; there is no other build.

    fingerprint = hashlib.sha256(
        plistlib.dumps({"Inputs": inputs, "HasMojave": has_mojave, "HasClassic": has_classic}, sort_keys=True)
    ).hexdigest()

    receipt = output / "BuildReceipt.plist"
    bin_sec = output / "Security"
    bin_sec_gz = output / "Security.gz"
    bin_sec105 = output / "Security-10.5"
    bin_sec105_gz = output / "Security-10.5.gz"
    bin_sec104 = output / "Security-10.4"
    bin_sec104_gz = output / "Security-10.4.gz"
    bin_curl = output / "curl-libressl"
    bin_curl_gz = output / "curl-libressl.gz"
    bin_wrap = output / "curl-wrapper"
    bin_curl104 = output / "curl-libressl-10.4"
    bin_curl104_gz = output / "curl-libressl-10.4.gz"
    bin_wrap104 = output / "curl-wrapper-10.4"
    ca_out = output / "cacert.pem"
    ca_out_gz = output / "cacert.pem.gz"
    classic_present = (
        bin_sec105.is_file() and bin_sec105_gz.is_file() and
        bin_sec104.is_file() and bin_sec104_gz.is_file() and
        bin_curl104.is_file() and bin_curl104_gz.is_file() and
        bin_wrap104.is_file()
    )
    if (receipt.is_file() and bin_sec.is_file() and bin_sec_gz.is_file() and
            bin_curl.is_file() and bin_curl_gz.is_file() and bin_wrap.is_file() and
            ca_out.is_file() and ca_out_gz.is_file() and classic_present):
        old = plistlib.loads(receipt.read_bytes())
        if (old.get("InputSHA256") == fingerprint and
                old.get("SecuritySHA256") == sha(bin_sec) and
                old.get("CurlSHA256") == sha(bin_curl) and
                old.get("CurlWrapperSHA256") == sha(bin_wrap) and
                old.get("CertsSHA256") == sha(ca_out)):
            return output

    output.mkdir(parents=True, exist_ok=True)
    lssl_cache = SOURCE / "Build/TLSFixLibreSSL"
    lssl_cache.mkdir(parents=True, exist_ok=True)
    curl_cache = SOURCE / "Build/TLSFixCurl"
    curl_cache.mkdir(parents=True, exist_ok=True)

    cc = moj_cc
    sdk = sdk_109
    arches = ("x86_64", "i386")

    clean_env = {
        k: v for k, v in os.environ.items()
        if k not in ("CFLAGS", "CPPFLAGS", "LDFLAGS", "MACOSX_DEPLOYMENT_TARGET")
    }

    with tempfile.TemporaryDirectory(prefix="tlsfix-build-", dir=output) as scratch:
        scratch = Path(scratch)
        slices = []
        for arch in arches:
            inc, libssl, libcrypto = build_libressl_slice(cc, sdk, arch, lssl_cache, jobs)
            out_slice = scratch / f"Security-{arch}"
            cmd = [
                str(cc), "-O2", "-Wall", "-Wextra",
                "-Wno-deprecated-declarations",
                "-arch", arch, "-isysroot", str(sdk),
                "-mmacosx-version-min=10.6",
                "-fvisibility=hidden", "-fblocks", "-dynamiclib",
                "-I", str(tls_dir),
                "-I", str(inc),
                str(tls_dir / "tlsfix_macos_engine.c"),
                str(tls_dir / "tlsfix_macos_shim.c"),
                str(libssl), str(libcrypto),
                "-framework", "CoreFoundation",
                "-Wl,-reexport_framework,Security",
                "-Wl,-install_name,/System/Library/Frameworks/Security.framework/Versions/A/SecuritX",
                "-Wl,-compatibility_version,1.0.0",
                "-Wl,-current_version,65000.0.0",
                f"-Wl,-exported_symbols_list,{tls_dir / 'exports.txt'}",
                "-Wl,-dead_strip",
                "-o", str(out_slice),
            ]
            subprocess.run(cmd, check=True, env=clean_env)
            subprocess.run([
                "install_name_tool",
                "-id", "/System/Library/Frameworks/Security.framework/Versions/A/Security",
                "-change",
                "/System/Library/Frameworks/Security.framework/Versions/A/Security",
                "/System/Library/Frameworks/Security.framework/Versions/A/SecuritS",
                str(out_slice),
            ], check=True)
            slices.append(out_slice)

        # Verify zero 10.7+-only libc symbols leaked into 10.6-targeted slices.
        forbidden = {"_strndup", "_strnlen", "_getline", "_getdelim",
                     "_arc4random_buf", "_arc4random_uniform", "_memmem",
                     "_memset_s", "_clock_gettime", "_getentropy", "_explicit_bzero"}
        for s in slices:
            undefs = set(subprocess.check_output(["nm", "-u", str(s)], text=True).split())
            bad = sorted(forbidden & undefs)
            if bad:
                raise RuntimeError(f"TLSFix slice {s.name} imports 10.7+-only symbols: {bad}")

        cand = scratch / "Security"
        if len(slices) > 1:
            subprocess.run(["lipo", "-create", *[str(s) for s in slices], "-output", str(cand)], check=True)
        else:
            slices[0].replace(cand)
        subprocess.run(["strip", "-x", str(cand)], check=True)
        subprocess.run(["codesign", "--force", "--sign", "-", str(cand)], check=True)
        cand.replace(bin_sec)
        bin_sec_gz.write_bytes(gzip.compress(bin_sec.read_bytes(), compresslevel=9, mtime=0))

        # Build static LibreSSL 4.2.3 curl + tiny toggle-aware wrapper (x86_64) for 10.6–10.8 & 10.13 Terminal HTTPS.
        # Standalone CLI binary runs natively as x86_64 on every 10.6–10.13 guest and halves serial transfer size.
        lssl_prefix = lssl_cache / "stage-x86_64/usr/local"
        c_slice = build_curl_slice(cc, sdk, "x86_64", lssl_prefix, curl_cache, jobs)
        undefs = set(subprocess.check_output(["nm", "-u", str(c_slice)], text=True).split())
        bad = sorted(forbidden & undefs)
        if bad:
            raise RuntimeError(f"TLSFix curl slice x86_64 imports 10.7+-only symbols: {bad}")

        cand_wrap = scratch / "curl-wrapper"
        subprocess.run([
            str(cc), "-O2", "-Wall", "-Wextra",
            "-arch", "x86_64", "-isysroot", str(sdk),
            "-mmacosx-version-min=10.6",
            str(tls_dir / "vim_curl_wrapper.c"),
            "-o", str(cand_wrap),
        ], check=True, env=clean_env)

        cand_curl = scratch / "curl-libressl"
        shutil.copyfile(c_slice, cand_curl)
        subprocess.run(["strip", str(cand_curl)], check=True)
        subprocess.run(["strip", str(cand_wrap)], check=True)
        subprocess.run(["codesign", "--force", "--sign", "-", str(cand_curl)], check=True)
        subprocess.run(["codesign", "--force", "--sign", "-", str(cand_wrap)], check=True)
        cand_curl.replace(bin_curl)
        bin_curl_gz.write_bytes(gzip.compress(bin_curl.read_bytes(), compresslevel=9, mtime=0))
        cand_wrap.replace(bin_wrap)

        # --- 10.5 Leopard (i386 + x86_64, no blocks, LC_REEXPORT_DYLIB supported) ---
        slices_105 = []
        for arch in ("x86_64", "i386"):
            inc, libssl, libcrypto = build_libressl_slice(
                cc, sdk_105, arch, lssl_cache, jobs, min_ver="10.5", tag=f"10.5-{arch}"
            )
            out_slice = scratch / f"Security-10.5-{arch}"
            cmd = [
                str(cc), "-O2", "-Wall", "-Wextra",
                "-Wno-deprecated-declarations",
                "-arch", arch, "-isysroot", str(sdk_105),
                "-mmacosx-version-min=10.5",
                "-DVIM_TLSFIX_NO_BLOCKS=1",
                "-fvisibility=hidden", "-dynamiclib",
                "-I", str(tls_dir), "-I", str(inc),
                str(tls_dir / "tlsfix_macos_engine.c"),
                str(tls_dir / "tlsfix_macos_shim.c"),
                str(libssl), str(libcrypto),
                "-framework", "CoreFoundation",
                "-Wl,-reexport_framework,Security",
                "-Wl,-install_name,/System/Library/Frameworks/Security.framework/Versions/A/SecuritX",
                "-Wl,-compatibility_version,1.0.0",
                "-Wl,-current_version,65000.0.0",
                f"-Wl,-exported_symbols_list,{tls_dir / 'exports-classic.txt'}",
                "-Wl,-dead_strip",
                "-o", str(out_slice),
            ]
            subprocess.run(cmd, check=True, env=clean_env)
            subprocess.run([
                "install_name_tool",
                "-id", "/System/Library/Frameworks/Security.framework/Versions/A/Security",
                "-change",
                "/System/Library/Frameworks/Security.framework/Versions/A/Security",
                "/System/Library/Frameworks/Security.framework/Versions/A/SecuritS",
                str(out_slice),
            ], check=True)
            slices_105.append(out_slice)
        cand105 = scratch / "Security-10.5"
        subprocess.run(["lipo", "-create", *[str(s) for s in slices_105], "-output", str(cand105)], check=True)
        subprocess.run(["strip", "-x", str(cand105)], check=True)
        cand105.replace(bin_sec105)
        bin_sec105_gz.write_bytes(gzip.compress(bin_sec105.read_bytes(), compresslevel=9, mtime=0))

        # --- 10.4 Tiger (i386 only, no blocks, no LC_UUID, LC_SUB_LIBRARY instead of LC_REEXPORT_DYLIB) ---
        inc104, libssl104, libcrypto104 = build_libressl_slice(
            cc, sdk_104, "i386", lssl_cache, jobs, min_ver="10.4", tag="10.4-i386"
        )
        cand104 = scratch / "Security-10.4"
        cmd104 = [
            str(cc), "-O2", "-Wall", "-Wextra",
            "-Wno-deprecated-declarations",
            "-arch", "i386", "-isysroot", str(sdk_104),
            "-mmacosx-version-min=10.4",
            "-fno-builtin-memchr", "-fno-stack-protector", "-DNDEBUG",
            "-DVIM_TLSFIX_NO_BLOCKS=1",
            "-fvisibility=hidden", "-dynamiclib",
            "-I", str(tls_dir), "-I", str(inc104),
            str(tls_dir / "tlsfix_macos_engine.c"),
            str(tls_dir / "tlsfix_macos_shim.c"),
            str(libssl104), str(libcrypto104),
            "-framework", "CoreFoundation",
            "-Wl,-reexport_framework,Security",
            "-Wl,-no_uuid",
            "-Wl,-install_name,/System/Library/Frameworks/Security.framework/Versions/A/SecuritX",
            "-Wl,-compatibility_version,1.0.0",
            "-Wl,-current_version,65000.0.0",
            f"-Wl,-exported_symbols_list,{tls_dir / 'exports-classic.txt'}",
            "-Wl,-dead_strip",
            "-lgcc_s.10.4",
            "-o", str(cand104),
        ]
        subprocess.run(cmd104, check=True, env=clean_env)
        subprocess.run([
            "install_name_tool",
            "-id", "/System/Library/Frameworks/Security.framework/Versions/A/Security",
            "-change",
            "/System/Library/Frameworks/Security.framework/Versions/A/Security",
            "/System/Library/Frameworks/Security.framework/Versions/A/SecuritS",
            str(cand104),
        ], check=True)
        patch_macho_sub_umbrella(cand104, b"Security", b"SecuritS")
        subprocess.run(["strip", "-x", str(cand104)], check=True)
        cand104.replace(bin_sec104)
        bin_sec104_gz.write_bytes(gzip.compress(bin_sec104.read_bytes(), compresslevel=9, mtime=0))

        # --- 10.4/10.5 i386 static LibreSSL curl + wrapper ---
        lssl104_prefix = lssl_cache / "stage-10.4-i386/usr/local"
        c104_slice = build_curl_slice(
            cc, sdk_104, "i386", lssl104_prefix, curl_cache, jobs, min_ver="10.4", tag="10.4-i386"
        )
        cand_wrap104 = scratch / "curl-wrapper-10.4"
        subprocess.run([
            str(cc), "-O2", "-Wall", "-Wextra",
            "-arch", "i386", "-isysroot", str(sdk_104),
            "-mmacosx-version-min=10.4",
            "-fno-stack-protector", "-DNDEBUG",
            "-Wl,-no_uuid", "-lgcc_s.10.4",
            str(tls_dir / "vim_curl_wrapper.c"),
            "-o", str(cand_wrap104),
        ], check=True, env=clean_env)
        cand_curl104 = scratch / "curl-libressl-10.4"
        shutil.copyfile(c104_slice, cand_curl104)
        subprocess.run(["strip", str(cand_curl104)], check=True)
        subprocess.run(["strip", str(cand_wrap104)], check=True)
        cand_curl104.replace(bin_curl104)
        bin_curl104_gz.write_bytes(gzip.compress(bin_curl104.read_bytes(), compresslevel=9, mtime=0))
        cand_wrap104.replace(bin_wrap104)
    # Stage the vendored trust store. The host's /etc/ssl/cert.pem is LibreSSL's
    # frozen 2021 bundle and lacks current roots (SSL.com 2022, used by
    # Cloudflare); TLSFix/cacert.pem is exported from Apple's System Roots.
    shutil.copyfile(tls_dir / "cacert.pem", ca_out)
    ca_out_gz.write_bytes(gzip.compress(ca_out.read_bytes(), compresslevel=9, mtime=0))

    receipt.write_bytes(plistlib.dumps({
        "FormatVersion": 2,
        "InputSHA256": fingerprint,
        "SecuritySHA256": sha(bin_sec),
        "CurlSHA256": sha(bin_curl),
        "CurlWrapperSHA256": sha(bin_wrap),
        "CertsSHA256": sha(ca_out),
        "GuestArchitecture": "+".join(arches),
        "Inputs": inputs,
    }))
    return output


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--output", type=Path, default=SOURCE / "Build/TLSFixGuestRuntime")
    p.add_argument("--jobs", type=int, default=8)
    a = p.parse_args()
    print(build(a.output, jobs=a.jobs))
