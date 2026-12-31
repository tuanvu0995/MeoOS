#!/usr/bin/env python3
"""Host test of what the Print dialog writes: the PDF file of rust/printkit, with and without a password, is read
back by the renderer of the PDF viewer (rust/pdfrender). One page is a picture, one is text set in the
embedded font.

usage: python3 tools/print-test.py [<cargo target directory>]"""
import os
import struct
import subprocess
import sys
import tempfile
import hostsdk  # noqa: F401  (SDKROOT on macOS)

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
target = sys.argv[1] if len(sys.argv) > 1 else os.path.join(tempfile.gettempdir(), "c3os-print-test")


def build(crate, *what):
    manifest = os.path.join(root, "rust", crate, "Cargo.toml")
    subprocess.run(["cargo", "build", "--release", "--manifest-path", manifest, "--target-dir", target, *what],
                   check=True)


def message(kind, body):
    return kind + struct.pack("<I", len(body)) + body


def ask(file, password, tiles=()):
    send = message(b"O", struct.pack("<H", len(password)) + password + file)
    send += b"".join(message(b"R", struct.pack("<6I", *t)) for t in tiles)
    data = subprocess.run([os.path.join(target, "release", "pdfrender")], input=send, capture_output=True,
                          timeout=60, check=True).stdout
    out, at = [], 0
    while at < len(data):
        length = struct.unpack_from("<I", data, at + 1)[0]
        out.append((data[at:at + 1], data[at + 5:at + 5 + length]))
        at += 5 + length
    return out


build("pdfrender")
build("printkit", "--example", "sample")
with tempfile.TemporaryDirectory() as folder:
    for password in (b"", b"a secret"):
        path = os.path.join(folder, "sample.pdf")
        subprocess.run([os.path.join(target, "release", "examples", "sample"), path, password.decode()], check=True)
        with open(path, "rb") as f:
            file = f.read()
        got = ask(file, password, [(0, 1000, 0, 0, 595, 842), (1, 1000, 0, 0, 595, 842)])
        assert got[0] == (b"D", struct.pack("<5I", 2, 59528, 84189, 59528, 84189)), got[0][:1]
        kind, body = got[1]
        assert kind == b"P", kind

        def pixel(x, y):
            value = struct.unpack_from("<I", body, 24 + 4 * (y * 595 + x))[0]
            return value >> 16 & 255, value >> 8 & 255, value & 255

        red, green, blue = pixel(300, 400)
        assert red > 240 and green < 16 and blue < 16, (red, green, blue)
        assert min(pixel(5, 5)) > 240, pixel(5, 5)
        # the letters of the text page: a font that did not load would leave the lines below the header empty
        kind, text = got[2]
        assert kind == b"P", kind
        dark = sum(1 for y in range(60, 120) for x in range(40, 400) if text[24 + 4 * (y * 595 + x)] < 128)
        assert dark > 200, f"{dark} dark pixels where the text is"
        if password:
            assert ask(file, b"") == [(b"E", b"\x02")], "opens without the password"
            assert ask(file, b"wrong") == [(b"E", b"\x02")], "opens with a wrong password"
print("print: passed")
