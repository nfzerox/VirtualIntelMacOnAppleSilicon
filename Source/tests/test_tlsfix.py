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

    def test_powerpc_slice_preservation_in_worker_and_session(self):
        import re, struct, tempfile
        worker_src = (SOURCE / "tools/HostInstall/install-worker.m").read_text()
        session_src = (SOURCE / "VirtualIntelMac/VIMSession.m").read_text()
        self.assertIn("MachODataMergingPowerPCSlices(", worker_src)
        self.assertIn("merge_ppc_slices()", session_src)
        self.assertIn('merge_ppc_slices \\"$dir/TLSFixSecurity\\" /System/Library/Frameworks/Security.framework/Versions/A/SecuritS', session_src)

        # Extract the exact Perl script from merge_ppc_slices() and exercise it on synthetic
        # Tiger (thin i386 shim + fat i386/ppc stock) and Leopard (fat i386/x86_64 shim + 4-way stock).
        m = re.search(r"merge_ppc_slices\(\) \{\\n\"\s*\"  /usr/bin/perl -e '\\n\"\s*(.*?)\"  ' \\\"\$1\\\" \\\"\$2\\\" \\\"\$3\\\"\\n\"", session_src, re.S)
        self.assertIsNotNone(m, "Failed to extract merge_ppc_slices Perl block from VIMSession.m")
        perl_lines = []
        for raw_line in m.group(1).splitlines():
            s = raw_line.strip()
            if s.startswith('"') and s.endswith('"'):
                s = s[1:-1]
                s = s.replace('\\n', '\n').replace('\\"', '"').replace('\\\\', '\\')
                perl_lines.append(s)
        perl_src = "".join(perl_lines)

        def make_thin(magic, cpu, sub, tag):
            return struct.pack("<III", magic, cpu, sub) + tag.ljust(64, b"\x00")

        def make_ppc_thin(magic_be, cpu_be, sub_be, tag):
            return struct.pack(">III", magic_be, cpu_be, sub_be) + tag.ljust(64, b"\x00")

        def make_fat(slices):
            out = bytearray(struct.pack(">II", 0xcafebabe, len(slices)) + b"\x00" * (20 * len(slices)))
            for idx, (cpu, sub, al, data) in enumerate(slices):
                page = 1 << al
                pad = (page - (len(out) % page)) % page
                out.extend(b"\x00" * pad)
                off = len(out)
                out.extend(data)
                struct.pack_into(">IIIII", out, 8 + idx * 20, cpu, sub, off, len(data), al)
            return bytes(out)

        def parse_fat(buf):
            magic, nfat = struct.unpack(">II", buf[:8])
            self.assertEqual(magic, 0xcafebabe)
            res = []
            for i in range(nfat):
                cpu, sub, off, sz, al = struct.unpack(">IIIII", buf[8 + i * 20:8 + (i + 1) * 20])
                self.assertEqual(off % (1 << al), 0)
                res.append((cpu, sub, al, buf[off:off + sz]))
            return res

        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            # Case 1: Tiger (thin i386 shim + fat i386/ppc stock)
            shim_i386 = make_thin(0xfeedface, 7, 3, b"SHIM_TIGER_I386")
            ppc_slice = make_ppc_thin(0xfeedface, 0x12, 0, b"STOCK_TIGER_PPC")
            orig_tiger = make_fat([(7, 3, 12, make_thin(0xfeedface, 7, 3, b"ORIG_I386")), (0x12, 0, 12, ppc_slice)])
            (td / "shim1").write_bytes(shim_i386)
            (td / "orig1").write_bytes(orig_tiger)
            subprocess.run(["/usr/bin/perl", "-e", perl_src, str(td / "shim1"), str(td / "orig1"), str(td / "out1")], check=True)
            slices1 = parse_fat((td / "out1").read_bytes())
            self.assertEqual([s[0] for s in slices1], [7, 0x12])
            self.assertEqual(slices1[0][3], shim_i386)
            self.assertEqual(slices1[1][3], ppc_slice)

            # Case 2: Leopard (fat i386/x86_64 shim + 4-way i386/ppc7400/ppc64/x86_64 stock)
            shim_x64 = make_thin(0xfeedfacf, 0x01000007, 3, b"SHIM_LEOPARD_X64")
            shim_fat = make_fat([(7, 3, 12, shim_i386), (0x01000007, 3, 12, shim_x64)])
            ppc7400 = make_ppc_thin(0xfeedface, 0x12, 100, b"STOCK_PPC7400")
            ppc64 = make_ppc_thin(0xfeedfacf, 0x01000012, 0, b"STOCK_PPC64")
            orig_leo = make_fat([
                (7, 3, 12, make_thin(0xfeedface, 7, 3, b"ORIG_I386")),
                (0x12, 100, 12, ppc7400),
                (0x01000012, 0, 12, ppc64),
                (0x01000007, 3, 12, make_thin(0xfeedfacf, 0x01000007, 3, b"ORIG_X64")),
            ])
            (td / "shim2").write_bytes(shim_fat)
            (td / "orig2").write_bytes(orig_leo)
            subprocess.run(["/usr/bin/perl", "-e", perl_src, str(td / "shim2"), str(td / "orig2"), str(td / "out2")], check=True)
            slices2 = parse_fat((td / "out2").read_bytes())
            self.assertEqual([(s[0], s[1]) for s in slices2], [(7, 3), (0x01000007, 3), (0x12, 100), (0x01000012, 0)])
            self.assertEqual(slices2[2][3], ppc7400)
            self.assertEqual(slices2[3][3], ppc64)


if __name__ == "__main__":
    unittest.main()
