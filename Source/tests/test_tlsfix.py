#!/usr/bin/env python3
"""Unit tests verifying the built TLSFix Security.framework shim ABI and packaging."""
from pathlib import Path
import subprocess
import unittest

SOURCE = Path(__file__).resolve().parents[1]
TLSFIX_OUT = SOURCE / "Build/TLSFixGuestRuntime"


class TestTLSFixArtifact(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(
            ["python3", str(SOURCE / "scripts/build-tlsfix.py"), "--output", str(TLSFIX_OUT)],
            check=True,
        )

    def test_outputs_present(self):
        self.assertTrue((TLSFIX_OUT / "Security").is_file())
        self.assertTrue((TLSFIX_OUT / "curl-libressl").is_file())
        self.assertTrue((TLSFIX_OUT / "curl-libressl.gz").is_file())
        self.assertTrue((TLSFIX_OUT / "curl-wrapper").is_file())
        self.assertTrue((TLSFIX_OUT / "cacert.pem").is_file())
        self.assertGreater((TLSFIX_OUT / "cacert.pem").stat().st_size, 100_000)

    def test_curl_companion_arches_and_deps(self):
        forbidden_imports = {
            "_strndup", "_strnlen", "_getline", "_getdelim",
            "_arc4random_buf", "_arc4random_uniform", "_memmem",
            "_memset_s", "_clock_gettime", "_getentropy", "_explicit_bzero",
        }
        moj_cc = SOURCE / "resources/xcode/XcodeMojave.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
        for name in ("curl-libressl", "curl-wrapper"):
            p = str(TLSFIX_OUT / name)
            arches = subprocess.check_output(["lipo", "-archs", p], text=True).split()
            self.assertIn("x86_64", arches)
            for arch in arches:
                otool_L = subprocess.check_output(["otool", "-L", "-arch", arch, p], text=True)
                for line in otool_L.splitlines()[1:]:
                    dep = line.strip().split()[0]
                    self.assertTrue(
                        dep.startswith(("/usr/lib/libSystem.", "/usr/lib/libz.", "/System/Library/Frameworks/")),
                        f"{name} ({arch}) links unexpected dylib: {dep}",
                    )
                nm_undef = set(subprocess.check_output(["nm", "-u", "-arch", arch, p], text=True).split())
                self.assertEqual(nm_undef & forbidden_imports, set())

    def test_universal_arches_and_reexport(self):
        sec = str(TLSFIX_OUT / "Security")
        arches = subprocess.check_output(["lipo", "-archs", sec], text=True).split()
        self.assertIn("x86_64", arches)
        moj_cc = SOURCE / "resources/xcode/XcodeMojave.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
        if moj_cc.is_file():
            self.assertEqual(set(arches), {"i386", "x86_64"})

        expected_exports = {
            line.strip() for line in (SOURCE / "TLSFix/exports.txt").read_text().splitlines()
            if line.strip() and not line.strip().startswith("#")
        }
        forbidden_imports = {
            "_strndup", "_strnlen", "_getline", "_getdelim",
            "_arc4random_buf", "_arc4random_uniform", "_memmem",
            "_memset_s", "_clock_gettime", "_getentropy", "_explicit_bzero",
        }
        for arch in arches:
            otool_l = subprocess.check_output(["otool", "-l", "-arch", arch, sec], text=True)
            self.assertIn("LC_REEXPORT_DYLIB", otool_l)
            self.assertIn("/System/Library/Frameworks/Security.framework/Versions/A/SecuritS", otool_l)
            if moj_cc.is_file():
                self.assertIn("LC_SEGMENT_SPLIT_INFO", otool_l)

            nm_exp = subprocess.check_output(["nm", "-gU", "-arch", arch, sec], text=True)
            exported = {line.split()[-1] for line in nm_exp.splitlines() if line.strip()}
            self.assertEqual(exported, expected_exports)
            # Zero leaked OpenSSL/LibreSSL symbols
            self.assertFalse(any(s.startswith(("_SSL_CTX", "_EVP_", "_X509_", "_BIO_")) for s in exported))

            nm_undef = set(subprocess.check_output(["nm", "-u", "-arch", arch, sec], text=True).split())
            self.assertEqual(nm_undef & forbidden_imports, set())

    def test_session_signs_patched_frameworks_on_library_validation_guests(self):
        session_src = (SOURCE / "VirtualIntelMac/VIMSession.m").read_text()
        self.assertIn('wantsCodesign=[@[@"elcapitan",@"sierra",@"highsierra",@"mojave"] containsObject:guest]', session_src)
        self.assertIn("ensure_adhoc_signed /System/Library/Frameworks/Security.framework/Versions/A/SecuritS", session_src)
        self.assertIn("ensure_adhoc_signed /System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCS", session_src)
        self.assertIn("ensure_adhoc_signed /System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolboS", session_src)
        self.assertIn('CODESIGN_ALLOCATE=\\"$dir/codesign_allocate\\" /usr/bin/codesign --force --sign -', session_src)

    def test_host_installer_stages_tlsfix_offline_before_shared_cache(self):
        worker_src = (SOURCE / "tools/HostInstall/install-worker.m").read_text()
        self.assertIn("static void StageTLSFix(", worker_src)
        idx_tls = worker_src.index("StageTLSFix(target,runtime,guest,attempt);")
        idx_cache = worker_src.index("StageNativeHFSSharedCaches(target,runtime,guest);", idx_tls)
        self.assertLess(idx_tls, idx_cache)

    def test_classic_10_4_and_10_5_artifacts(self):
        sdk104 = SOURCE / "resources/sdk/MacOSX10.4u.sdk"
        sdk105 = SOURCE / "resources/sdk/MacOSX10.5.sdk"
        if not (sdk104.is_dir() and sdk105.is_dir()):
            self.skipTest("10.4/10.5 SDKs not installed")
        for name in ("Security-10.5", "Security-10.5.gz", "Security-10.4", "Security-10.4.gz",
                     "curl-libressl-10.4", "curl-libressl-10.4.gz", "curl-wrapper-10.4"):
            self.assertTrue((TLSFIX_OUT / name).is_file(), f"missing {name}")

        sec104 = str(TLSFIX_OUT / "Security-10.4")
        self.assertEqual(subprocess.check_output(["lipo", "-archs", sec104], text=True).split(), ["i386"])
        otool_104 = subprocess.check_output(["otool", "-l", sec104], text=True)
        self.assertIn("LC_SUB_UMBRELLA", otool_104)
        self.assertIn("sub_umbrella SecuritS", otool_104)
        self.assertNotIn("LC_UUID", otool_104)
        self.assertNotIn("LC_REEXPORT_DYLIB", otool_104)
        undef_104 = set(subprocess.check_output(["nm", "-u", sec104], text=True).split())
        self.assertEqual(undef_104 & {"___stack_chk_fail", "___stack_chk_guard", "___eprintf"}, set())

        sec105 = str(TLSFIX_OUT / "Security-10.5")
        self.assertEqual(set(subprocess.check_output(["lipo", "-archs", sec105], text=True).split()), {"i386", "x86_64"})
        for arch in ("i386", "x86_64"):
            otool_105 = subprocess.check_output(["otool", "-l", "-arch", arch, sec105], text=True)
            self.assertIn("LC_REEXPORT_DYLIB", otool_105)
            self.assertIn("/System/Library/Frameworks/Security.framework/Versions/A/SecuritS", otool_105)

        naming_src = (SOURCE / "VirtualIntelMac/VIMOSNaming.h").read_text()
        self.assertIn('@"tiger",@"leopard",@"snowleopard"', naming_src)


if __name__ == "__main__":
    unittest.main()
