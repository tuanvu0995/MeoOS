#!/usr/bin/env python3
"""Host test of the PDF render helper (rust/pdfrender): build it for this computer and talk to it as an app does.

usage: python3 tools/pdfrender-test.py [<cargo target directory>]

It makes its own small documents, so it needs nothing but cargo (and hayro in cargo's cache or a network)."""
import os
import struct
import subprocess
import sys
import tempfile
import hostsdk  # noqa: F401  (SDKROOT on macOS)

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
target = sys.argv[1] if len(sys.argv) > 1 else os.path.join(tempfile.gettempdir(), "c3os-pdfrender-test")
manifest = os.path.join(root, "rust", "pdfrender", "Cargo.toml")
subprocess.run(["cargo", "build", "--release", "--manifest-path", manifest, "--target-dir", target], check=True)
helper = os.path.join(target, "release", "pdfrender")


def document(pages):
    """A document of A4 pages with a line of text in a font it does not carry and a red square."""
    content = b"BT /F1 24 Tf 60 760 Td (Test page) Tj ET 1 0 0 rg 0 0 100 100 re f"
    kids = b" ".join(b"%d 0 R" % (5 + i) for i in range(pages))
    objects = [b"<</Type/Catalog/Pages 2 0 R>>", b"<</Type/Pages/Kids[%s]/Count %d>>" % (kids, pages),
               b"<</Length %d>>stream\n%s\nendstream" % (len(content), content),
               b"<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>"]
    objects += [b"<</Type/Page/Parent 2 0 R/MediaBox[0 0 595 842]/Contents 3 0 R"
                b"/Resources<</Font<</F1 4 0 R>>>>>>"] * pages
    out, offsets = bytearray(b"%PDF-1.7\n"), []
    for i, body in enumerate(objects):
        offsets.append(len(out))
        out += b"%d 0 obj\n%s\nendobj\n" % (i + 1, body)
    table = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    out += b"".join(b"%010d 00000 n \n" % o for o in offsets)
    out += b"trailer\n<</Size %d/Root 1 0 R>>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, table)
    return bytes(out)


def message(kind, body):
    return kind + struct.pack("<I", len(body)) + body


def replies(data):
    at = 0
    while at < len(data):
        kind, length = data[at:at + 1], struct.unpack_from("<I", data, at + 1)[0]
        yield kind, data[at + 5:at + 5 + length]
        at += 5 + length


def ask(file, tiles=()):
    send = message(b"O", struct.pack("<H", 0) + file)
    send += b"".join(message(b"R", struct.pack("<6I", *t)) for t in tiles)
    done = subprocess.run([helper], input=send, capture_output=True, timeout=60, check=True)
    return list(replies(done.stdout))


def pixel(body, width, x, y):
    return struct.unpack_from("<I", body, 24 + 4 * (y * width + x))[0]


# two pages: their sizes in hundredths of a point
got = ask(document(2), [(0, 1000, 0, 0, 595, 842), (1, 2000, 0, 1484, 200, 200)])
assert got[0] == (b"D", struct.pack("<5I", 2, 59500, 84200, 59500, 84200)), got[0]
# the whole first page at one pixel per point: the red square at the bottom left, white paper, black text
kind, body = got[1]
assert kind == b"P" and len(body) == 24 + 595 * 842 * 4
assert pixel(body, 595, 50, 792) == 0xFF0000 and pixel(body, 595, 300, 400) == 0xFFFFFF
assert any(pixel(body, 595, x, y) == 0 for x in range(60, 200) for y in range(60, 90)), "no text"
# a corner of the second page at twice the size
kind, body = got[2]
assert kind == b"P" and pixel(body, 200, 100, 100) == 0xFF0000
# what cannot be read says so and ends
assert ask(b"not a PDF") == [(b"E", b"\x01")]
# a request that is too large ends the helper without an answer
assert [k for k, _ in ask(document(1), [(0, 1000, 0, 0, 100000, 10)])] == [b"D"]
print("pdfrender: passed")
