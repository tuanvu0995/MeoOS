"""Packing of the glyph atlases and icon masks of the other interface sizes (docs/graphics/ui-scale.md), used by
sdk/tools/genfont.py --scaled and sdk/tools/design/genicons.py --scaled. lib/lzunpack.c unpacks, on the running system.

The format is byte-wise LZ77, lossless, a sequence of tokens. A token byte t below 0x80 is followed by t + 1
literal bytes. Otherwise it is a copy of (t & 0x7f) + 3 bytes from 'distance' bytes back in the output, the
distance being the next two bytes (little-endian, 1 to 65535); a distance of 1 repeats one byte."""

MIN_COPY, MAX_COPY, MAX_LITERALS, MAX_DISTANCE = 4, 130, 128, 65535
CHAIN = 64                                  # earlier places tried for a copy


def pack(data):
    out, literals, seen = bytearray(), bytearray(), {}

    def flush():
        for at in range(0, len(literals), MAX_LITERALS):
            piece = literals[at:at + MAX_LITERALS]
            out.append(len(piece) - 1)
            out.extend(piece)
        literals.clear()

    def note(at):
        seen.setdefault(data[at:at + MIN_COPY], []).append(at)

    at = 0
    while at < len(data):
        best, distance = 0, 0
        for old in reversed(seen.get(data[at:at + MIN_COPY], [])[-CHAIN:]):
            if at - old > MAX_DISTANCE:
                break
            n = 0
            while n < MAX_COPY and at + n < len(data) and data[old + n] == data[at + n]:
                n += 1
            if n > best:
                best, distance = n, at - old
        if best >= MIN_COPY:
            flush()
            out.extend((0x80 | (best - 3), distance & 0xff, distance >> 8))
            for i in range(at, at + best):
                note(i)
            at += best
        else:
            note(at)
            literals.append(data[at])
            at += 1
    flush()
    return bytes(out)


def checksum(data):
    """FNV-1a, 32 bits: tests/host/test_ui_scale.c compares what was unpacked with it."""
    h = 2166136261
    for byte in data:
        h = (h ^ byte) * 16777619 & 0xffffffff
    return h


def c_array(name, data):
    """The C array of the packed form of data."""
    packed = pack(data)
    lines = [f'static const uint8_t {name}[{len(packed)}] = {{']
    lines += ['  ' + ','.join(str(b) for b in packed[i:i + 32]) + ',' for i in range(0, len(packed), 32)]
    return lines + ['};']
