#!/usr/bin/env python3
"""Build the MeoOS root CA bundle (docs/network/https.md) from a PEM file of trusted root certificates.

    tools/mkcabundle.py cacert.pem roots.c3ca               convert a PEM bundle
    tools/mkcabundle.py --fetch data/ca                     download Mozilla's set as published by the curl
                                                            project (https://curl.se/ca/cacert.pem) and write
                                                            data/ca/cacert.pem and data/ca/roots.c3ca
    tools/mkcabundle.py --check data/ca                     fail unless those two files hold the same set
    tools/mkcabundle.py --list data/ca/roots.c3ca           print what a bundle contains

data/ca/cacert.pem is the source: the certificates alone, installed as they are for programs that read PEM
(kernel/cacerts.c). roots.c3ca is made from it and checked against it by every build.

The bundle keeps only what certificate verification needs from each root (a "trust anchor"): the subject
name, the public key and the name constraints. Layout, all integers little endian:

    "C3CA"  u8 version (1)  3 zero bytes
    u32 date      Unix time of the source data; of two bundles the system uses the one with the later date
    u32 count
    count times:  u16 subject length, u16 public key length, u16 name constraints length (0 = none),
                  then the three DER values (each without its outer SEQUENCE header)
    32 bytes      SHA-256 of everything before it

Only the Python standard library is used.
"""
import base64, calendar, hashlib, os, re, struct, sys, time, urllib.request

SOURCE_URL = "https://curl.se/ca/cacert.pem"
MAGIC = b"C3CA"


def tlv(buf, pos):
    """One DER element at pos: (tag, start of value, end of value)."""
    tag = buf[pos]
    n = buf[pos + 1]
    pos += 2
    if n & 0x80:
        k = n & 0x7F
        if k == 0 or k > 4:
            raise ValueError("bad DER length")
        n = int.from_bytes(buf[pos:pos + k], "big")
        pos += k
    if pos + n > len(buf):
        raise ValueError("DER element runs past the end")
    return tag, pos, pos + n


def children(buf, start, end):
    out = []
    while start < end:
        tag, s, e = tlv(buf, start)
        out.append((tag, s, e))
        start = e
    return out


def anchor(der):
    """(subject, spki, name_constraints) of one certificate, each without the outer SEQUENCE header."""
    tag, s, e = tlv(der, 0)
    if tag != 0x30:
        raise ValueError("not a certificate")
    tbs = children(der, s, e)[0]
    f = children(der, tbs[1], tbs[2])
    i = 1 if f[0][0] == 0xA0 else 0            # explicit version; absent in v1 certificates
    # serial, signature algorithm, issuer, validity, subject, subjectPublicKeyInfo
    subject, spki = f[i + 4], f[i + 5]
    if subject[0] != 0x30 or spki[0] != 0x30:
        raise ValueError("unexpected certificate layout")
    constraints = b""
    for tag, s, e in f[i + 6:]:
        if tag != 0xA3:                         # [3] extensions
            continue
        _, xs, xe = tlv(der, s)
        for _, es, ee in children(der, xs, xe):
            parts = children(der, es, ee)
            if der[parts[0][1]:parts[0][2]] == b"\x55\x1d\x1e":     # id-ce-nameConstraints 2.5.29.30
                octets = parts[-1]
                t, cs, ce = tlv(der, octets[1])
                if t != 0x30:
                    raise ValueError("bad name constraints")
                constraints = der[cs:ce]
    return der[subject[1]:subject[2]], der[spki[1]:spki[2]], constraints


def common_name(subject):
    """Best effort: the last printable attribute value of a subject, for --list."""
    name = "?"
    for _, s, e in children(subject, 0, len(subject)):
        for _, a, b in children(subject, s, e):
            v = children(subject, a, b)
            if len(v) == 2 and v[1][0] in (0x0C, 0x13, 0x14, 0x16):
                name = subject[v[1][1]:v[1][2]].decode("utf-8", "replace")
    return name


def build(pem_text):
    m = re.search(r"Certificate data from Mozilla as of: (.+?) GMT", pem_text)
    date = calendar.timegm(time.strptime(m.group(1), "%a %b %d %H:%M:%S %Y")) if m else int(time.time())
    blocks = re.findall(r"-----BEGIN CERTIFICATE-----(.+?)-----END CERTIFICATE-----", pem_text, re.S)
    if not blocks:
        raise SystemExit("no certificates found")
    out = bytearray(MAGIC + bytes([1, 0, 0, 0]) + struct.pack("<II", date, len(blocks)))
    for b in blocks:
        subject, spki, nc = anchor(base64.b64decode(b))
        if max(len(subject), len(spki), len(nc)) > 0xFFFF:
            raise SystemExit("certificate field too large")
        out += struct.pack("<HHH", len(subject), len(spki), len(nc)) + subject + spki + nc
    out += hashlib.sha256(out).digest()
    return bytes(out), date, len(blocks)


def certificates(pem_text):
    """The same PEM without the publisher's descriptions: the date line build() reads, and the certificates."""
    date = re.search(r"Certificate data from Mozilla as of: .+? GMT", pem_text)
    blocks = re.findall(r"-----BEGIN CERTIFICATE-----.+?-----END CERTIFICATE-----", pem_text, re.S)
    if not date:
        raise SystemExit("not the PEM file of the curl project: it has no date line")
    head = "## Mozilla's root CA set (MPL-2.0), from %s\n## %s\n" % (SOURCE_URL, date.group(0))
    return head + "".join(b + "\n" for b in blocks)


def paths(folder):
    return os.path.join(folder, "cacert.pem"), os.path.join(folder, "roots.c3ca")


def parse(data):
    if data[:4] != MAGIC or data[4] != 1 or hashlib.sha256(data[:-32]).digest() != data[-32:]:
        raise SystemExit("not a valid MeoOS CA bundle")
    date, count = struct.unpack_from("<II", data, 8)
    pos, names = 16, []
    for _ in range(count):
        a, b, c = struct.unpack_from("<HHH", data, pos)
        pos += 6
        names.append((common_name(data[pos:pos + a]), c))
        pos += a + b + c
    if pos != len(data) - 32:
        raise SystemExit("bundle has trailing data")
    return date, names


def main(argv):
    if len(argv) == 3 and argv[1] == "--list":
        date, names = parse(open(argv[2], "rb").read())
        for name, nc in names:
            print(name + ("   (name constraints)" if nc else ""))
        print("%d roots, source data of %s UTC" % (len(names), time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(date))))
        return 0
    if len(argv) != 3:
        print(__doc__)
        return 2
    if argv[1] == "--check":
        pem, out = paths(argv[2])
        text = open(pem, encoding="utf-8").read()
        if certificates(text) != text or build(text)[0] != open(out, "rb").read():
            print("%s and %s do not match: run tools/mkcabundle.py --fetch %s" % (pem, out, argv[2]), file=sys.stderr)
            return 1
        return 0
    if argv[1] == "--fetch":
        raw = urllib.request.urlopen(SOURCE_URL, timeout=60).read()
        print("downloaded %s, sha256 %s" % (SOURCE_URL, hashlib.sha256(raw).hexdigest()))
        pem, out = paths(argv[2])
        text = certificates(raw.decode("utf-8"))
    else:
        out, pem = argv[2], None
        text = open(argv[1], "rb").read().decode("utf-8", "replace")
    data, date, count = build(text)
    parse(data)
    if pem:
        open(pem, "w", encoding="utf-8").write(text)
    open(out, "wb").write(data)
    print("%s: %d roots, %d bytes, source data of %s UTC" %
          (out, count, len(data), time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(date))))
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))
