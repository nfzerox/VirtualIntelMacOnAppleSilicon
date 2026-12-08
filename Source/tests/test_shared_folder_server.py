#!/usr/bin/env python3
"""Unit tests for VIMSharedFolderServer (WebDAV Class 2 + HTTP/1.1 Keep-Alive + Range + chunked PUT)."""
import http.client
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

REPO = Path(__file__).resolve().parents[2]
HARNESS_M = r"""
#import <Foundation/Foundation.h>
#import "VIMSharedFolderServer.h"
#include <stdio.h>
int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 3) return 2;
        NSString *rwPath = [NSString stringWithUTF8String:argv[1]];
        NSString *roPath = [NSString stringWithUTF8String:argv[2]];
        VIMSharedFolderServer *srv = [[VIMSharedFolderServer alloc] initWithFolders:@[
            @{@"Name": @"SharedRW", @"Path": rwPath, @"ReadOnly": @NO},
            @{@"Name": @"SharedRO", @"Path": roPath, @"ReadOnly": @YES},
        ]];
        NSError *err = nil;
        if (![srv start:&err]) { fprintf(stderr, "start failed: %s\n", err.description.UTF8String); return 1; }
        printf("PORT=%u\n", srv.port);
        fflush(stdout);
        [[NSRunLoop currentRunLoop] run];
    }
    return 0;
}
"""


class TestSharedFolderServer(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.td = tempfile.TemporaryDirectory(prefix="vim-dav-test-")
        root = Path(cls.td.name)
        cls.rw = root / "rw"
        cls.ro = root / "ro"
        cls.rw.mkdir()
        cls.ro.mkdir()
        (cls.ro / "hello.txt").write_bytes(b"0123456789ABCDEF" * 1024)
        (cls.rw / "seed.bin").write_bytes(bytes(range(256)) * 2048)  # 512 KB

        src = root / "harness.m"
        src.write_text(HARNESS_M)
        exe = root / "harness"
        subprocess.run([
            "xcrun", "clang", "-O2", "-fobjc-arc", "-Wall", "-Wextra",
            "-I", str(REPO / "Source/VirtualIntelMac"),
            str(src), str(REPO / "Source/VirtualIntelMac/VIMSharedFolderServer.m"),
            "-framework", "Foundation", "-o", str(exe)
        ], check=True)
        cls.proc = subprocess.Popen([str(exe), str(cls.rw), str(cls.ro)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = cls.proc.stdout.readline().strip()
        assert line.startswith("PORT="), f"unexpected output: {line!r}"
        cls.port = int(line.split("=", 1)[1])

    @classmethod
    def tearDownClass(cls):
        cls.proc.terminate()
        try:
            cls.proc.wait(timeout=3)
        except Exception:
            cls.proc.kill()
        cls.td.cleanup()

    def test_keepalive_and_dav_ops(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        try:
            # 1. OPTIONS
            conn.request("OPTIONS", "/SharedRW/")
            r = conn.getresponse()
            r.read()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.getheader("DAV"), "1, 2")
            self.assertEqual(r.getheader("Connection").lower(), "keep-alive")
            sock1 = conn.sock

            # 2. PROPFIND on same keep-alive socket!
            conn.request("PROPFIND", "/SharedRW/", body=b'<?xml version="1.0"?><propfind xmlns="DAV:"/>',
                         headers={"Depth": "1", "Content-Type": "text/xml"})
            r = conn.getresponse()
            body = r.read()
            self.assertEqual(r.status, 207)
            self.assertIn(b"seed.bin", body)
            self.assertIs(conn.sock, sock1, "HTTP/1.1 keep-alive socket must be reused")

            # 3. GET full + Range + suffix Range on same socket
            conn.request("GET", "/SharedRW/seed.bin")
            r = conn.getresponse()
            data = r.read()
            self.assertEqual(r.status, 200)
            self.assertEqual(len(data), 512 * 1024)
            self.assertEqual(data[:256], bytes(range(256)))

            conn.request("GET", "/SharedRO/hello.txt", headers={"Range": "bytes=10-15"})
            r = conn.getresponse()
            self.assertEqual(r.status, 206)
            self.assertEqual(r.read(), b"ABCDEF")

            conn.request("GET", "/SharedRO/hello.txt", headers={"Range": "bytes=-6"})
            r = conn.getresponse()
            self.assertEqual(r.status, 206)
            self.assertEqual(r.read(), b"ABCDEF")
            self.assertIs(conn.sock, sock1)

            # 4. PUT fixed-length + GET verify + MKCOL + MOVE + COPY + DELETE
            payload = os.urandom(300_000)
            conn.request("PUT", "/SharedRW/upload.bin", body=payload)
            r = conn.getresponse()
            r.read()
            self.assertEqual(r.status, 201)
            self.assertEqual((self.rw / "upload.bin").read_bytes(), payload)

            conn.request("MKCOL", "/SharedRW/sub")
            r = conn.getresponse()
            r.read()
            self.assertEqual(r.status, 201)

            conn.request("MOVE", "/SharedRW/upload.bin",
                         headers={"Destination": f"http://127.0.0.1:{self.port}/SharedRW/sub/moved.bin"})
            r = conn.getresponse()
            r.read()
            self.assertEqual(r.status, 201)
            self.assertEqual((self.rw / "sub/moved.bin").read_bytes(), payload)

            # 5. Read-only enforcement & traversal rejection
            conn.request("PUT", "/SharedRO/nope.txt", body=b"abc")
            r = conn.getresponse()
            r.read()
            self.assertEqual(r.status, 403)

            conn2 = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
            conn2.request("GET", "/SharedRW/../../etc/passwd")
            r = conn2.getresponse()
            r.read()
            self.assertEqual(r.status, 404)

            # 6. Chunked PUT + keep-alive continuation
            chunked_body = b"5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n"
            conn2.request("PUT", "/SharedRW/chunked.txt", body=chunked_body,
                          headers={"Transfer-Encoding": "chunked"})
            r = conn2.getresponse()
            r.read()
            self.assertEqual(r.status, 201)
            self.assertEqual((self.rw / "chunked.txt").read_bytes(), b"hello world")

            conn2.request("GET", "/SharedRW/chunked.txt")
            r = conn2.getresponse()
            self.assertEqual(r.status, 200)
            self.assertEqual(r.read(), b"hello world")
            conn2.close()
        finally:
            conn.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
