"""Run with Python 3 on Windows. Only the loopback interface is used."""

import hashlib
import http.server
from pathlib import Path
import struct
import subprocess
import tempfile
import threading
import unittest


PAYLOAD = bytes(range(256)) * 4096
SHA = hashlib.sha256(PAYLOAD).hexdigest()
OBJECT = struct.pack("<8sIQ", b"MW4FIL01", 0, len(PAYLOAD)) + PAYLOAD
CUT = 350000


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        server = self.server
        if self.path != server.path:
            self.send_error(404)
            return
        data = server.data
        start = int(self.headers.get("Range", "bytes=0-")[6:-1])
        server.starts.append(start)
        if server.mode == "ignore":
            start = 0
        if start >= len(data):
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{len(data)}")
            self.end_headers()
            return
        self.send_response(206 if start else 200)
        if start:
            self.send_header("Content-Range", f"bytes {start}-{len(data)-1}/{len(data)}")
        self.send_header("Content-Length", str(len(data) - start))
        self.end_headers()
        body = data[start:]
        if server.mode == "cut" and len(server.starts) == 1:
            body = body[:CUT]  # EOF before Content-Length, no HTTP error
        elif server.mode == "bad":
            body = body[:-1] + b"!"
        self.wfile.write(body)


class Downloads(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "probe.exe"
        source = Path(__file__).with_name("patcher_downloads.cpp").resolve()
        candidates = (
            Path(r"C:\Program Files\Microsoft Visual Studio\2022\Community"),
            Path(r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"),
        )
        scripts = (root / "VC/Auxiliary/Build/vcvarsall.bat" for root in candidates)
        vcvars = next(script for script in scripts if script.is_file())
        subprocess.run(
            f'call "{vcvars}" x86 >nul && cl /nologo /MT /EHsc /utf-8 /DUNICODE '
            f'/D_UNICODE "{source}" /Fe:probe.exe /link advapi32.lib ole32.lib '
            'uuid.lib shell32.lib user32.lib winhttp.lib',
            cwd=tmp.name, shell=True, check=True)
        cls.server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        cls.addClassCleanup(cls.server.server_close)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.addClassCleanup(cls.server.shutdown)

    def check_fetch(self, copies, expected, mode="", partial=b"", cached=None):
        server = self.server
        server.path = "/textures/" + SHA if copies else "/movie"
        server.data = OBJECT if copies else PAYLOAD
        server.mode = mode
        server.starts = []
        with tempfile.TemporaryDirectory(dir=self.exe.parent) as tmp:
            root = Path(tmp)
            (root / "cache").mkdir()
            final = root / "cache" / SHA if copies else root / "movie"
            part = final.with_name(final.name + ".mw4patch-part")
            if partial:
                part.write_bytes(partial)
            if cached is not None:
                final.write_bytes(cached)
            result = subprocess.run(
                [self.exe, f"http://127.0.0.1:{server.server_port}/", SHA,
                 str(len(PAYLOAD)), str(copies)],
                cwd=root, timeout=20, capture_output=True)
            self.assertEqual(result.returncode, 1 if mode == "bad" else 0, result.stderr)
            self.assertEqual(server.starts, expected)
            self.assertFalse(part.exists())
            if mode == "bad":
                self.assertFalse(final.exists())
                self.assertFalse((root / "mw4patch-hd-textures").exists())
                return
            self.assertEqual(final.read_bytes(), server.data)
            for i in range(copies):
                path = root / "mw4patch-hd-textures" / f"{i}.dds"
                self.assertEqual(path.read_bytes(), PAYLOAD)

    def test_resume(self):
        for copies, data in [(0, PAYLOAD), (1, OBJECT)]:
            with self.subTest(copies=copies):
                self.check_fetch(copies, [CUT], partial=data[:CUT])
                self.check_fetch(copies, [0, CUT], "cut")
                self.check_fetch(copies, [CUT], "ignore", partial=b"x" * CUT)
                self.check_fetch(copies, [CUT, 0], partial=b"x" * CUT)
                self.check_fetch(copies, [len(data)], partial=data)
                self.check_fetch(copies, [len(data), 0], partial=b"x" * len(data))
                self.check_fetch(copies, [CUT, 0], "bad", partial=data[:CUT])

    def test_shared_texture(self):
        self.check_fetch(32, [], cached=OBJECT)
        self.check_fetch(32, [0], cached=b"broken")
        self.check_fetch(32, [0], cached=OBJECT[:-1] + b"!")
        self.check_fetch(32, [0], "bad", cached=b"broken")


if __name__ == "__main__":
    unittest.main(verbosity=2)
