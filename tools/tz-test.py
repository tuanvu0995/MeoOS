#!/usr/bin/env python3
"""Host test for the time zone table and its two readers. Python 3.9+ standard library, cc and rustc.

1. Builds the table with tools/mktz.py and reads it back with a small reader of its own.
2. Compares every stored history, change by change, with what Python's zoneinfo says for that zone
   (the host's compiled tzdata; it must be the same release as third_party/tzdata, or the test stops).
3. Writes expected results from zoneinfo for every name in the table (around every change, at random
   instants, inside every gap and overlap) and runs them through lib/tz.c (tools/test_tz.c, built with the
   address and undefined-behaviour sanitizers) and sdk/rust/meokit/src/tz.rs (tools/test_tz.rs).

Usage: tools/tz-test.py [--links common|all|none] [--keep DIR]
"""
import argparse
import bisect
import datetime
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import zoneinfo
import hostsdk  # noqa: F401  (SDKROOT on macOS)

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import mktz  # noqa: E402

UTC = datetime.timezone.utc
EPOCH = datetime.datetime(1970, 1, 1)
BEGIN = mktz.utc_seconds(mktz.FIRST_YEAR)
END = mktz.utc_seconds(mktz.END_YEAR)
EDGE = 2 * 86400                # keep test instants this far inside the range
SCAN_STEP = 12 * 3600           # zoneinfo is sampled this often when looking for its changes


def read_table(data):
    """A reader independent of the two under test: names, and per name (types, [(utc, type)])."""
    (magic, version, nzones, nhist, ncities, zones_off, hist_off, cities_off, str_off, str_len, begin, end,
     release) = struct.unpack_from("<4sHHHHIIIIIII8s", data)
    assert magic == b"C3TZ" and version == 1 and (begin, end) == (BEGIN, END)

    def text(off):
        return data[str_off + off:data.index(b"\0", str_off + off)].decode("ascii")

    hists = []
    for i in range(nhist):
        off = struct.unpack_from("<I", data, hist_off + 4 * i)[0]
        ntrans, ntypes, _ = struct.unpack_from("<HBB", data, off)
        types = []
        for k in range(ntypes):
            utoff, dst, abbr = struct.unpack_from("<iB7s", data, off + 4 + 12 * k)
            types.append((utoff, abbr.rstrip(b"\0").decode("ascii"), bool(dst)))
        times = struct.unpack_from("<%dI" % ntrans, data, off + 4 + 12 * ntypes)
        index = data[off + 4 + 12 * ntypes + 4 * ntrans:][:ntrans]
        assert list(times) == sorted(set(times)) and all(k < ntypes for k in index)
        hists.append((types, list(zip(times, index))))
    zones = {}
    for i in range(nzones):
        name, hist = struct.unpack_from("<HH", data, zones_off + 4 * i)
        zones[text(name)] = hist
    assert list(zones) == sorted(zones, key=lambda n: n.encode()) and len(zones) == nzones
    cities = []
    for i in range(ncities):
        city, country, zone = struct.unpack_from("<HHH", data, cities_off + 6 * i)
        cities.append((text(city), text(country), list(zones)[zone]))
    return release.rstrip(b"\0").decode("ascii"), zones, hists, cities


def state(zone, utc):
    """(offset, abbreviation, dst) of a zoneinfo zone at a UTC instant."""
    t = datetime.datetime.fromtimestamp(utc, UTC).astimezone(zone)
    return int(t.utcoffset().total_seconds()), t.tzname(), bool(t.dst())


def first_change(zone, lo, hi):
    """The first instant in (lo, hi] whose state differs from the state at lo."""
    before = state(zone, lo)
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if state(zone, mid) == before:
            lo = mid
        else:
            hi = mid
    return hi


def zoneinfo_history(zone):
    """State at BEGIN and every change in (BEGIN, END), found by sampling and bisection."""
    first = current = state(zone, BEGIN)
    changes = []
    at = BEGIN
    while at < END - 1:
        nxt = min(at + SCAN_STEP, END - 1)
        while state(zone, nxt) != current:
            when = first_change(zone, at, nxt)
            current = state(zone, when)
            changes.append((when, current))
            at = when
        at = nxt
    return first, changes


def local_fields(zone, utc):
    t = datetime.datetime.fromtimestamp(utc, UTC).astimezone(zone)
    return "%d %d %d %d %d %d %d %d %d %s" % (t.year, t.month, t.day, (t.weekday() + 1) % 7, t.hour, t.minute,
                                              t.second, t.utcoffset().total_seconds(), bool(t.dst()), t.tzname())


def expected_utc(zone, naive):
    """What local_to_utc must give, worked out with zoneinfo only: the first occurrence of a local time,
    or the first instant after the gap it falls in. Returns (utc, 'plain' | 'overlap' | 'gap')."""
    found = []
    for fold in (0, 1):
        aware = naive.replace(tzinfo=zone, fold=fold)
        utc = int((naive - EPOCH).total_seconds() - aware.utcoffset().total_seconds())
        shown = datetime.datetime.fromtimestamp(utc, UTC).astimezone(zone).replace(tzinfo=None)
        found.append((utc, shown == naive))
    valid = [u for u, ok in found if ok]
    if valid:
        return min(valid), "overlap" if len(set(valid)) > 1 else "plain"
    lo, hi = sorted(u for u, _ in found)        # the change that skips this time lies between the two
    return first_change(zone, lo - 1, hi), "gap"


def local_line(name, zone, local_seconds, counts):
    naive = EPOCH + datetime.timedelta(seconds=local_seconds)
    utc, kind = expected_utc(zone, naive)
    counts[kind] += 1
    return "L %s %d %d %d %d %d %d %d" % (name, naive.year, naive.month, naive.day, naive.hour, naive.minute,
                                         naive.second, utc)


def vectors(zones, hists, cities, rng):
    """Expected results for both readers. Returns (lines, counts by kind)."""
    lines, counts = [], {"plain": 0, "overlap": 0, "gap": 0}
    seen = set()
    for name, hist in zones.items():
        zone = zoneinfo.ZoneInfo(name)
        types, trans = hists[hist]
        full = hist not in seen                 # one name per history gets every change; the others a sample
        seen.add(hist)
        instants = [rng.randrange(BEGIN + EDGE, END - EDGE) for _ in range(120 if full else 40)]
        local = [u + rng.randrange(-50000, 50000) for u in instants[:40 if full else 10]]
        previous = types[0][0]
        for when, kind in trans if full else rng.sample(trans, min(4, len(trans))):
            if BEGIN + EDGE < when < END - EDGE:
                instants += [when - 1, when, when + 1, when - 3600, when + 3600]
                # local times on both sides of the change, and inside the gap or overlap it makes
                a, b = sorted((when + previous, when + types[kind][0]))
                local += [a - 1, a, a + 1, (a + b) // 2, b - 1, b, b + 1]
            previous = types[kind][0]
        lines += ["U %s %d %s" % (name, u, local_fields(zone, u)) for u in instants]
        lines += [local_line(name, zone, s, counts) for s in local]

    # cases written by hand, independent of zoneinfo: zone, local time, UTC
    known = [
        ("Europe/Berlin", (2026, 3, 29, 1, 59, 59), 1774745999),         # last second before the gap
        ("Europe/Berlin", (2026, 3, 29, 2, 0, 0), 1774746000),           # gap: 01:00 UTC, when CEST starts
        ("Europe/Berlin", (2026, 3, 29, 2, 30, 0), 1774746000),
        ("Europe/Berlin", (2026, 3, 29, 3, 0, 0), 1774746000),           # first valid time after the gap
        ("Europe/Berlin", (2026, 10, 25, 2, 30, 0), 1792888200),         # overlap: the CEST one, 00:30 UTC
        ("Europe/Berlin", (2026, 10, 25, 3, 0, 0), 1792893600),          # after the overlap: CET, 02:00 UTC
        ("America/New_York", (2026, 3, 8, 2, 30, 0), 1772953200),        # gap: 07:00 UTC
        ("America/New_York", (2026, 11, 1, 1, 30, 0), 1793511000),       # overlap: the EDT one, 05:30 UTC
        ("Australia/Lord_Howe", (2026, 10, 4, 2, 15, 0), 1791041400),    # half-hour gap: 15:30 UTC
        ("Australia/Lord_Howe", (2026, 4, 5, 1, 45, 0), 1775313900),     # half-hour overlap: 14:45 UTC
        ("Asia/Ho_Chi_Minh", (2026, 12, 24, 14, 40, 0), 1798098000),     # no daylight saving
        ("Asia/Kathmandu", (2026, 1, 1, 0, 0, 0), 1767204900),           # +05:45
        ("Asia/Ho_Chi_Minh", (1970, 1, 1, 6, 59, 59), -1),               # before 1970 in UTC: refused
    ]
    for name, t, utc in known:
        lines.append("L %s %d %d %d %d %d %d %d" % ((name,) + t + (utc,)))
    lines += ["X " + n for n in ("Europe/Berli", "Europe/Berlin2", "europe/berlin", "Zulu0", "A", "~")]
    lines += ["K %d %s\t%s;%s" % (i, zone, city, country) for i, (city, country, zone) in enumerate(cities)]
    for query in ("", "ho chi", "VIET", "united", "york", "zzz", "a", "Sao Paulo;"):
        hits = sum(query.lower() in city.lower() or query.lower() in country.lower() for city, country, _ in cities)
        lines.append("S %d %s" % (hits, query))
    return lines, counts


def run(cmd, **kw):
    return subprocess.run(cmd, cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)


def main():
    ap = argparse.ArgumentParser(description="Test the time zone table and readers against zoneinfo.")
    ap.add_argument("--keep", metavar="DIR", help="leave the table, vectors and test programs in DIR")
    ap.add_argument("--links", choices=("common", "all", "none"), default="common",
                    help="the mktz.py link set to test (default: common, the one that ships)")
    args = ap.parse_args()
    out = args.keep or tempfile.mkdtemp(prefix="tz-test-")
    os.makedirs(out, exist_ok=True)
    failed = 0
    try:
        table, stats = mktz.build(link_mode=args.links)
        table_path = os.path.join(out, "tzdata.bin")
        with open(table_path, "wb") as f:
            f.write(table)
        release, zones, hists, cities = read_table(table)
        print("table: %d bytes, %d names, %d histories, %d cities, tzdata %s"
              % (len(table), len(zones), len(hists), len(cities), stats["version"]))

        host = ""
        for base in zoneinfo.TZPATH:
            try:
                with open(os.path.join(base, "+VERSION")) as f:
                    host = f.read().strip()
            except OSError:
                pass
            try:
                with open(os.path.join(base, "tzdata.zi")) as f:
                    host = host or f.readline().split()[-1].split("-")[0]
            except OSError:
                pass
            if host:
                break
        if host != release:
            print("SKIP: the host's zoneinfo is tzdata %s, the table is %s; they cannot be compared"
                  % (host or "of unknown version", release))
            return 2

        # 1. every history, change by change
        compared = changes = 0
        done = set()
        for name, hist in zones.items():
            if hist in done:
                continue
            done.add(hist)
            types, trans = hists[hist]
            want = zoneinfo_history(zoneinfo.ZoneInfo(name))
            have = (types[0], [(when, types[k]) for when, k in trans])
            compared += 1
            changes += len(trans)
            if have != want:
                failed += 1
                diff = sorted(set(have[1]) ^ set(want[1]))[:4]
                print("FAIL history of %s: start %r, zoneinfo %r; first differences %r" % (name, have[0], want[0], diff))
        print("histories: %d compared with zoneinfo (%d changes), %d differ" % (compared, changes, failed))

        # 2. both readers against expected results
        lines, counts = vectors(zones, hists, cities, random.Random(20261224))
        vec_path = os.path.join(out, "vectors.txt")
        with open(vec_path, "w") as f:
            f.write("\n".join(lines) + "\n")
        print("vectors: %d (local to UTC: %d plain, %d in a gap, %d in an overlap)"
              % (len(lines), counts["plain"], counts["gap"], counts["overlap"]))
        if not counts["gap"] or not counts["overlap"]:
            failed += 1
            print("FAIL: no gap or no overlap among the vectors")

        cc = os.environ.get("CC", "cc")
        rustc = os.environ.get("RUSTC") or shutil.which("rustc") or os.path.expanduser("~/.cargo/bin/rustc")
        builds = [
            ("C reader", [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                          "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Isdk/include", "-Iinclude",
                          "tools/test_tz.c", "lib/tz.c", "-o", os.path.join(out, "test_tz_c")]),
            ("Rust reader", [rustc, "--edition", "2021", "-O", "-C", "overflow-checks=on", "-D", "warnings",
                             "-A", "dead_code", "tools/test_tz.rs", "-o", os.path.join(out, "test_tz_rs")]),
        ]
        for what, cmd in builds:
            r = run(cmd)
            if r.returncode == 0:
                r = run([cmd[-1], table_path, vec_path])
            print("%s: %s" % (what, r.stdout.strip() or "no output"))
            failed += r.returncode != 0
    finally:
        if not args.keep:
            shutil.rmtree(out, ignore_errors=True)
    print("FAILED" if failed else "PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
