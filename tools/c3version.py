#!/usr/bin/env python3
"""The system version X.Y.Z as the 32-bit number that update images, the boot state and /var/update.last hold:
major << 20 | minor << 10 | patch, each part at most 1023, never 0 (0 means "no version" on the disk).

Numbers below 1024 are what systems built before X.Y.Z were numbered with (1, 2, 3, ...); they order below
0.1.0 and are written as plain numbers. lib/ab.c (ab_version_text) and the Software Update page format the same
way. See docs/system/updates.md, "Version numbers".

    c3version.py number X.Y.Z     print the number; used by the Makefile"""
import re, sys

PART_MAX = 1023
PLAIN_BELOW = 1024


def number(text):
    """"X.Y.Z" as its number. ValueError for anything else, a part over 1023, or 0.0.0."""
    m = re.fullmatch(r"([0-9]{1,4})\.([0-9]{1,4})\.([0-9]{1,4})", text)
    if not m or any(int(p) > PART_MAX for p in m.groups()):
        raise ValueError("a version is X.Y.Z with every part from 0 to %d, not %r" % (PART_MAX, text))
    major, minor, patch = map(int, m.groups())
    value = major << 20 | minor << 10 | patch
    if not value:
        raise ValueError("version 0.0.0 is not allowed")
    return value


def parse(text):
    """number(), or a plain integer from 1 to 2^32 - 1 as older images were numbered."""
    if re.fullmatch(r"[0-9]+", text):
        value = int(text)
        if not 0 < value < 1 << 32:
            raise ValueError("a version number is from 1 to %d, not %s" % ((1 << 32) - 1, text))
        return value
    return number(text)


def text(value):
    """How a version number is written."""
    if value < PLAIN_BELOW:
        return str(value)
    return "%d.%d.%d" % (value >> 20, value >> 10 & PART_MAX, value & PART_MAX)


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] != "number":
        sys.exit(__doc__)
    try:
        print(number(sys.argv[2]))
    except ValueError as e:
        sys.exit("c3version: %s" % e)
