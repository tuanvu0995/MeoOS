#!/usr/bin/env python3
"""Build the MeoOS time zone table from IANA tzdata. Python 3 standard library only.

Reads third_party/tzdata/tzdata.zi (the zic source of one tzdata release in its compact form) and
tools/tz-cities.txt, and writes one binary table with every zone and link name, the UTC offset changes of
each zone from 2000 to 2040, and the city list. The format is described in docs/apps/clock.md; the readers are
lib/tz.c and sdk/rust/meokit/src/tz.rs.

Usage: tools/mktz.py [-o tzdata.bin] [--links common|all|none] [--zi FILE] [--cities FILE] [--stats]

--links chooses which of tzdata's links (second names for a zone) go in: "common" (the default) keeps the
ones written as Area/City plus UTC and GMT and drops the legacy spellings; "all" keeps every link; "none"
keeps only the zones themselves.

The compiler below follows what zic does (outzone() in zic.c) for the subset of the input language that
tzdata.zi uses. tools/tz-test.py checks its output against Python's zoneinfo.
"""
import argparse
import datetime
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_ZI = os.path.join(HERE, "..", "third_party", "tzdata", "tzdata.zi")
DEFAULT_CITIES = os.path.join(HERE, "tz-cities.txt")

MAGIC = b"C3TZ"
FORMAT_VERSION = 1
HEADER_SIZE = 48
FIRST_YEAR = 2000               # the table holds the changes in [FIRST_YEAR, END_YEAR)
END_YEAR = 2041
ABBR_MAX = 6                    # characters; the type record has room for 6 and a NUL
MAX_YEAR = 9999                 # "max" in a rule's TO column

# Links kept by --links common: names in a geographic area, less the Australian state names, plus two words.
LINK_AREAS = {"Africa", "America", "Antarctica", "Arctic", "Asia", "Atlantic", "Australia", "Europe", "Indian",
              "Pacific"}
LINK_LEGACY = {"Australia/" + n for n in ("ACT", "LHI", "NSW", "North", "Queensland", "South", "Tasmania",
                                          "Victoria", "West", "Yancowinna")}
LINK_WORDS = {"UTC", "GMT"}

MONTHS = ["january", "february", "march", "april", "may", "june", "july", "august", "september", "october",
          "november", "december"]
WEEKDAYS = ["monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday"]   # date.weekday()


def epoch_day(year, month, day):
    """Days from 1970-01-01 to the given date."""
    return datetime.date(year, month, day).toordinal() - 719163


def utc_seconds(year):
    return epoch_day(year, 1, 1) * 86400


def by_prefix(word, names, what):
    """Index of the only name that starts with word (tzdata.zi shortens names to a unique prefix)."""
    hits = [i for i, n in enumerate(names) if n.startswith(word.lower())]
    if len(hits) != 1:
        raise ValueError("bad %s '%s'" % (what, word))
    return hits[0]


def parse_time(text):
    """'2', '2:30', '-1:00', '24:00', '2s', '-' -> (seconds, suffix letter or '')."""
    suffix = ""
    if text and text[-1].isalpha():
        text, suffix = text[:-1], text[-1]
    if text in ("", "-"):
        return 0, suffix
    sign = -1 if text.startswith("-") else 1
    parts = [int(p) for p in text.lstrip("-").split(":")]
    parts += [0] * (3 - len(parts))
    return sign * (parts[0] * 3600 + parts[1] * 60 + parts[2]), suffix


def clock_kind(suffix):
    """AT and UNTIL suffix: 'w' wall clock (default), 's' standard time, 'u' UTC."""
    if suffix in ("", "w"):
        return "w"
    if suffix == "s":
        return "s"
    if suffix in ("u", "g", "z"):
        return "u"
    raise ValueError("bad time suffix '%s'" % suffix)


def day_in_month(year, month, on):
    """Epoch day of an ON field ('8', 'lastSu', 'Su>=8', 'Sa<=30') in a month (0-11) of a year."""
    first = epoch_day(year, month + 1, 1)
    next_first = epoch_day(year + (month == 11), (month + 1) % 12 + 1, 1)
    if on.startswith("last"):
        want = by_prefix(on[4:], WEEKDAYS, "weekday")
        day = next_first - 1
        return day - (datetime.date.fromordinal(day + 719163).weekday() - want) % 7
    for op in (">=", "<="):
        if op in on:
            name, number = on.split(op)
            want = by_prefix(name, WEEKDAYS, "weekday")
            day = first + int(number) - 1
            have = datetime.date.fromordinal(day + 719163).weekday()
            return day + (want - have) % 7 if op == ">=" else day - (have - want) % 7
    return first + int(on) - 1


class Rule:
    """One R line: in the years first..last the clock changes to 'save' at a given moment."""

    def __init__(self, fields):
        frm, to, _, month, on, at, save, letter = fields
        self.first = int(frm)
        self.last = self.first if "only".startswith(to) else MAX_YEAR if "maximum".startswith(to) else int(to)
        self.month = by_prefix(month, MONTHS, "month")
        self.on = on
        self.at, suffix = parse_time(at)
        self.kind = clock_kind(suffix)
        self.save, suffix = parse_time(save)
        self.dst = {"": self.save != 0, "s": False, "d": True}[suffix]
        self.letter = "" if letter == "-" else letter

    def moment(self, year):
        """The change in the given year, in seconds, on the clock named by self.kind."""
        return day_in_month(year, self.month, self.on) * 86400 + self.at


class Until:
    """The UNTIL columns of a zone line: year [month [day [time]]]."""

    def __init__(self, fields):
        year = int(fields[0])
        month = by_prefix(fields[1], MONTHS, "month") if len(fields) > 1 else 0
        at, suffix = parse_time(fields[3]) if len(fields) > 3 else (0, "")
        self.year = year
        self.kind = clock_kind(suffix)
        self.moment = day_in_month(year, month, fields[2] if len(fields) > 2 else "1") * 86400 + at


def to_utc(moment, kind, stdoff, save):
    """Turn a moment on a wall, standard or UTC clock into UTC seconds."""
    if kind == "u":
        return moment
    return moment - stdoff - (save if kind == "w" else 0)


def numeric_abbr(offset):
    """The %z form: +hh, +hhmm or +hhmmss."""
    sign = "-" if offset < 0 else "+"
    offset = abs(offset)
    text = "%02d" % (offset // 3600)
    if offset % 3600:
        text += "%02d" % (offset // 60 % 60)
    if offset % 60:
        text += "%02d" % (offset % 60)
    return sign + text


def abbreviation(fmt, letter, dst, offset):
    """Fill in a zone line's FORMAT: 'GMT/BST', 'E%sT', '%z' or a fixed text. None if it needs a letter."""
    if "/" in fmt:
        return fmt.split("/")[1 if dst else 0]
    if "%s" in fmt:
        return None if letter is None else fmt.replace("%s", letter)
    return fmt.replace("%z", numeric_abbr(offset))


def parse_zi(path):
    """Read a zic source file. Returns (version, rules by name, zone lines by name, links name -> target)."""
    version, rules, zones, links = "", {}, {}, {}
    lines = None
    with open(path, encoding="utf-8") as f:
        for raw in f:
            if raw.startswith("# version "):
                version = raw.split()[2]
            fields = raw.split("#")[0].split()
            if not fields:
                continue
            if fields[0] == "R":
                rules.setdefault(fields[1], []).append(Rule(fields[2:10]))
                lines = None
            elif fields[0] == "L":
                links[fields[2]] = fields[1]
                lines = None
            elif fields[0] == "Z":
                lines = zones.setdefault(fields[1], [])
                lines.append(fields[2:])
            elif lines is not None:
                lines.append(fields)            # continuation of the zone above
            else:
                raise ValueError("unexpected line: " + raw.strip())
    return version, rules, zones, links


def compile_zone(lines, rules, last_year):
    """All changes of one zone as (utc, offset, dst, abbr), in the order zic finds them, and the type in
    effect before the first one."""
    trans, default = [], None
    use_start, start = False, 0
    for fields in lines:
        stdoff = parse_time(fields[0])[0]
        fmt = fields[2]
        until = Until(fields[3:]) if len(fields) > 3 else None
        save = 0
        if fields[1] not in rules:                  # "-" or a fixed amount of saving
            save = parse_time(fields[1])[0]
            kind = (stdoff + save, save != 0, abbreviation(fmt, "", save != 0, stdoff + save))
            if use_start:
                trans.append((start,) + kind)
            else:
                default = kind
        else:
            ruleset = rules[fields[1]]
            start_off, start_abbr = stdoff, None
            stop = min(until.year if until else last_year, last_year)
            for year in range(min(r.first for r in ruleset), stop + 1):
                todo = [r for r in ruleset if r.first <= year <= r.last]
                while todo:
                    rule = min(todo, key=lambda r: to_utc(r.moment(year), r.kind, stdoff, save))
                    when = to_utc(rule.moment(year), rule.kind, stdoff, save)
                    todo.remove(rule)
                    abbr = abbreviation(fmt, rule.letter, rule.dst, stdoff + rule.save)
                    if until and when >= to_utc(until.moment, until.kind, stdoff, save):
                        if start_abbr is None and stdoff + rule.save == start_off:
                            start_abbr = abbr
                        break
                    save = rule.save
                    if use_start and when == start:
                        use_start = False
                    if use_start:
                        if when < start:
                            start_off, start_abbr = stdoff + save, abbr
                            continue
                        if start_abbr is None and start_off == stdoff + save:
                            start_abbr = abbr
                    trans.append((when, stdoff + save, rule.dst, abbr))
            if use_start:
                dst = start_off != stdoff
                if start_abbr is None:
                    start_abbr = abbreviation(fmt, None, dst, start_off)
                if start_abbr is None:
                    raise ValueError("no abbreviation at the start of a zone line: " + " ".join(fields))
                trans.append((start, start_off, dst, start_abbr))
        use_start = until is not None
        if until:
            start = to_utc(until.moment, until.kind, stdoff, save)
    return trans, default


def history(lines, rules):
    """The part of a zone the table stores: (types, [(utc, type index)]); types[0] holds before the first
    change. A type is (offset, dst, abbr)."""
    trans, current = compile_zone(lines, rules, END_YEAR)
    begin, end = utc_seconds(FIRST_YEAR), utc_seconds(END_YEAR)
    latest = {}
    for when, off, dst, abbr in trans:              # at one instant the change found last wins
        latest[when] = (off, dst, abbr)
    merged = []
    for when in sorted(latest):
        # As zic's writezone() does: when this change comes no later, on the local clock, than the change
        # before it did, the type in between never showed on a clock, and that change leads straight here.
        # (A zone that moves to a new standard time at the very moment daylight saving starts.)
        if merged:
            before = merged[-2][1] if len(merged) > 1 else current
            if before and when + merged[-1][1][0] <= merged[-1][0] + before[0]:
                merged[-1] = (merged[-1][0], latest[when])
                continue
        merged.append((when, latest[when]))
    changes = []
    for when, kind in merged:
        if when >= end:
            break
        if when <= begin:
            current = kind
        else:
            changes.append((when, kind))
    if current is None:
        raise ValueError("zone has no type at the start of the range")
    types, out = [current], []
    for when, kind in changes:
        if kind == current:                         # a rule that changes nothing
            continue
        current = kind
        if kind not in types:
            types.append(kind)
        out.append((when, types.index(kind)))
    for off, _, abbr in types:
        if abbr is None or not 0 < len(abbr) <= ABBR_MAX or abs(off) >= 2 ** 31:
            raise ValueError("unusable type %r" % ((off, abbr),))
    return tuple(types), tuple(out)


def read_cities(path, names):
    """tools/tz-cities.txt: 'City;Country;Zone' lines. Returns the list sorted by city."""
    cities = []
    with open(path, encoding="ascii") as f:
        for number, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            parts = [p.strip() for p in line.split(";")]
            if len(parts) != 3 or not all(parts):
                raise ValueError("%s:%d: expected City;Country;Zone" % (path, number))
            if parts[2] not in names:
                raise ValueError("%s:%d: unknown zone %s" % (path, number, parts[2]))
            cities.append(tuple(parts))
    cities.sort(key=lambda c: (c[0].lower(), c[1].lower()))
    return cities


def keep_link(name, mode):
    """Whether a link name goes into the table. "common" drops what tzdata keeps only for old software:
    US/Pacific, Brazil/East, Japan, Eire, EST, Etc/Zulu, Australia/NSW and the like."""
    if mode == "all":
        return True
    if mode == "none":
        return False
    return name in LINK_WORDS or (name.split("/")[0] in LINK_AREAS and "/" in name and name not in LINK_LEGACY)


class Strings:
    """The string pool: NUL-terminated, each text stored once, addressed by a 16-bit offset."""

    def __init__(self):
        self.data = bytearray()
        self.seen = {}

    def add(self, text):
        if text not in self.seen:
            self.seen[text] = len(self.data)
            self.data += text.encode("ascii") + b"\0"
        return self.seen[text]


def build(zi=DEFAULT_ZI, cities_path=DEFAULT_CITIES, link_mode="common"):
    """Returns (table bytes, statistics)."""
    version, rules, zones, all_links = parse_zi(zi)
    links = {name: target for name, target in all_links.items() if keep_link(name, link_mode)}
    histories, hist_of = [], {}
    for name in sorted(zones):
        h = history(zones[name], rules)
        if h not in histories:
            histories.append(h)
        hist_of[name] = histories.index(h)
    def zone_of(name):                              # the zone a link leads to
        while name in all_links:
            name = all_links[name]
        return name

    for name in links:
        hist_of[name] = hist_of[zone_of(name)]
    names = sorted(hist_of, key=lambda n: n.encode("ascii"))
    # a city whose zone name was left out as a link points at the zone itself
    cities = [(city, country, zone if zone in hist_of else zone_of(zone))
              for city, country, zone in read_cities(cities_path, set(zones) | set(all_links))]

    pool = Strings()
    zone_part = b"".join(struct.pack("<HH", pool.add(n), hist_of[n]) for n in names)
    city_part = b"".join(struct.pack("<HHH", pool.add(c), pool.add(k), names.index(z)) for c, k, z in cities)
    if len(pool.data) > 0xFFFF:
        raise ValueError("string pool over 64 KB")

    zones_off = HEADER_SIZE
    hist_off = zones_off + len(zone_part)
    cities_off = hist_off + 4 * len(histories)
    str_off = cities_off + len(city_part)
    records_off = (str_off + len(pool.data) + 3) & ~3
    index, records = b"", b""
    for types, trans in histories:
        index += struct.pack("<I", records_off + len(records))
        rec = struct.pack("<HBB", len(trans), len(types), 0)
        for off, dst, abbr in types:
            rec += struct.pack("<iB7s", off, int(dst), abbr.encode("ascii"))
        rec += b"".join(struct.pack("<I", when) for when, _ in trans)
        rec += bytes(kind for _, kind in trans)
        records += rec + b"\0" * (-len(rec) % 4)
    header = MAGIC + struct.pack("<HHHHIIIIIII8s", FORMAT_VERSION, len(names), len(histories), len(cities),
                                 zones_off, hist_off, cities_off, str_off, len(pool.data),
                                 utc_seconds(FIRST_YEAR), utc_seconds(END_YEAR), version.split("-")[0].encode("ascii")[:7])
    assert len(header) == HEADER_SIZE
    table = header + zone_part + index + city_part + bytes(pool.data)
    table += b"\0" * (records_off - len(table)) + records
    stats = {"version": version, "names": len(names), "zones": len(zones), "links": len(links),
             "histories": len(histories), "cities": len(cities), "bytes": len(table),
             "strings": len(pool.data), "changes": sum(len(t) for _, t in histories)}
    return table, stats


def main():
    ap = argparse.ArgumentParser(description="Build the MeoOS time zone table.")
    ap.add_argument("-o", "--output", default="tzdata.bin")
    ap.add_argument("--zi", default=DEFAULT_ZI, help="zic source file (default: the vendored tzdata.zi)")
    ap.add_argument("--cities", default=DEFAULT_CITIES)
    ap.add_argument("--links", choices=("common", "all", "none"), default="common",
                    help="which link names to include (default: common)")
    ap.add_argument("--stats", action="store_true", help="print what the table holds")
    args = ap.parse_args()
    table, stats = build(args.zi, args.cities, args.links)
    with open(args.output, "wb") as f:
        f.write(table)
    if args.stats:
        print("tzdata %(version)s: %(names)d names (%(zones)d zones, %(links)d links), %(histories)d histories, "
              "%(changes)d changes, %(cities)d cities, %(strings)d bytes of names, %(bytes)d bytes" % stats)
    return 0


if __name__ == "__main__":
    sys.exit(main())
