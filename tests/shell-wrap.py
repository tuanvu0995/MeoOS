#!/usr/bin/env python3
"""Test of the shell's line editor on lines that wrap at the edge of the screen, run inside QEMU.

    tests/shell-wrap.py [--kernel build-arm64/c3os.elf] [--columns 20] [--colour]

The serial console cannot tell its width, so the test sets COLUMNS and the shell lays the line out for a
screen that wide. Everything the shell writes while a line is typed and edited is fed to a small model of
a terminal (plain xterm rules: autowrap with a pending wrap at the right edge, CR, LF, backspace,
ESC [ n A, ESC [ n B, ESC [ n C, ESC [ J, ESC [ K, the colours of ESC [ n m, a two-column character that does not fit goes whole to the next
row). The screen and the cursor of the model are then compared with where the text and the cursor
should be, and every row of the line but the last must have been wrapped by the terminal, so that a resize can
join them. With --colour the shell is told to colour the line and to suggest (HIGHLIGHT=1), which draws it
by another way; the grey suggestion is left out of the comparison. Prints one line per case and a PASS/FAIL count; the exit status is 0 when everything passed.
"""
import argparse, os, re, sys, unicodedata
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_console import Console, PROMPT

LEFT, HOME, END, UP, DEL, BS = '\x1b[D', '\x1b[H', '\x1b[F', '\x1b[A', '\x1b[3~', '\x7f'


def width(ch):
    if unicodedata.category(ch) in ('Mn', 'Me', 'Cf'):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ('W', 'F') else 1


class Screen:
    """What a terminal shows after the bytes it was sent"""
    def __init__(self, cols):
        self.cols, self.r, self.c, self.pending, self.cell = cols, 0, 0, False, {}
        self.soft = set()                               # rows that the terminal wrapped into the next one
        self.sgr, self.colour = 0, {}                   # the colour being written, the colour of each cell

    def feed(self, text):
        i = 0
        while i < len(text):
            ch = text[i]; i += 1
            if ch == '\x1b':
                m = re.match(r'\[([0-9;?]*)([A-Za-z])', text[i:])
                if not m:
                    raise ValueError('unknown escape sequence: %r' % text[i - 1:i + 8])
                i += m.end()
                n = int(m.group(1)) if m.group(1).isdigit() else 1
                k = m.group(2)
                if k == 'm':                            # a colour does not move anything
                    self.sgr = int(m.group(1) or 0)
                    continue
                self.pending = False
                if k in 'JK':                           # a row cleared to its end no longer goes on
                    self.soft = set() if m.group(1) == '2' else {r for r in self.soft if r < self.r}
                if k == 'B': self.r += n
                elif k == 'A': self.r = max(0, self.r - n)
                elif k == 'C': self.c = min(self.cols - 1, self.c + n)
                elif k == 'H': self.r = self.c = 0
                elif k == 'K': self.erase(lambda r, c: r == self.r and c >= self.c)
                elif k == 'J' and m.group(1) == '2': self.cell = {}
                elif k == 'J': self.erase(lambda r, c: r > self.r or (r == self.r and c >= self.c))
                else: raise ValueError('escape sequence the model does not know: %r' % m.group(0))
            elif ch == '\r': self.c, self.pending = 0, False
            elif ch == '\n': self.r += 1
            elif ch == '\b': self.c, self.pending = max(0, self.c - 1), False
            elif ch == '\x07': pass
            else:
                w = width(ch)
                if w == 0:
                    continue                        # drawn over the cell before it
                if self.pending or self.c + w > self.cols:
                    self.soft.add(self.r)
                    self.r, self.c, self.pending = self.r + 1, 0, False
                self.erase(lambda r, c: r == self.r and self.c <= c < self.c + w)
                self.cell[(self.r, self.c)] = ch
                self.colour[(self.r, self.c)] = self.sgr
                self.c += w
                if self.c >= self.cols:
                    self.c, self.pending = self.cols - 1, True

    def erase(self, where):
        for k in [k for k in self.cell if where(*k)]:
            del self.cell[k]

    def rows(self, grey=True):
        out = []
        cells = [k for k in self.cell if grey or self.colour.get(k) != 90]
        for r in range(max([k[0] for k in cells] + [0]) + 1):
            line, c = '', 0
            for col in sorted(k[1] for k in cells if k[0] == r):
                line += ' ' * (col - c) + self.cell[(r, col)]
                c = col + width(self.cell[(r, col)])
            out.append(line)
        return out


def expect(cols, text, cursor):
    """Rows of the screen and (row, column) of the cursor for `text` with the cursor before text[cursor]"""
    rows, r, c, pos = [''], 0, 0, None
    for i, ch in enumerate(text + '\0'):
        w = 0 if ch == '\0' else width(ch)
        if c + w > cols or (c == cols and (w or ch == '\0')):
            rows.append(''); r += 1; c = 0
        if i == cursor:
            pos = (r, c)
        if ch == '\0' or w == 0:
            continue
        rows[r] += ' ' * (c - sum(width(x) for x in rows[r])) + ch
        c += w
    while len(rows) > 1 and not rows[-1]:
        rows.pop()
    return rows, pos


def trim(rows):
    """Blanks at the end of a row and blank rows at the end look the same as nothing"""
    rows = [r.rstrip(' ') for r in rows]
    while len(rows) > 1 and not rows[-1]:
        rows.pop()
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--kernel', default='build-arm64/c3os.elf')
    ap.add_argument('--columns', default=20, type=int)
    ap.add_argument('--colour', action='store_true')
    a = ap.parse_args()
    disk = os.path.join(os.path.dirname(a.kernel) or '.', 'shell-wrap-disk.img')
    if os.path.exists(disk):
        os.remove(disk)
    c = Console(a.kernel, disk)
    W = a.columns
    wide = '\u4e2d'
    # (name, lines to run first, keys typed at the prompt, the line that should be there, cursor index in it)
    long = 'echo ' + 'a' * 30
    fill = 'echo ' + 'x' * (W - 13 - 5)             # ends exactly at the right edge behind the 13-column prompt
    cases = [
        ('a command longer than one row',            [], long, long, len(long)),
        ('insert in the middle of it',               [], long + LEFT * 20 + 'XYZ', long[:15] + 'XYZ' + long[15:], 18),
        ('text ending exactly at the right edge',    [], fill, fill, len(fill)),
        ('one more character, then backspace',       [], fill + 'y' + BS, fill, len(fill)),
        ('delete back across the row edge',          [], fill + 'yz' + BS * 4, fill[:-2], len(fill) - 2),
        ('Home on a wrapped line',                   [], long + HOME, long, 0),
        ('Home, then End',                           [], long + HOME + END, long, len(long)),
        ('Delete at the start of a wrapped line',    [], long + HOME + DEL * 5, long[5:], 0),
        ('a wide character that does not fit',       [], fill[:-1] + wide, fill[:-1] + wide, len(fill)),
        ('insert before it, filling the row',        [], fill[:-1] + wide + LEFT + 'y', fill[:-1] + 'y' + wide, len(fill)),
        ('a wide character ending at the edge',      [], fill[:-2] + wide, fill[:-2] + wide, len(fill) - 1),
        ('a shorter history line after a long one',  ['echo short', long], UP + UP, 'echo short', 10),
        ('Ctrl-K in the first row of three',         [], long + HOME + '\x1b[C' * 3 + '\x0b', 'ech', 3),
        ('Ctrl-U on a wrapped line, then typing',    [], long + '\x15' + 'ok', 'ok', 2),
    ]
    passed = 0
    try:
        c.login()
        c.run('COLUMNS=%d' % W)
        if a.colour:
            c.run('HIGHLIGHT=1')
        prompt = 'root@meoos:~# '
        for name, before, keys, line, cursor in cases:
            for cmd in before:
                c.run(cmd)
            c.buf = b''
            c.send('\x0c' + keys)                   # Ctrl-L: start from an empty screen
            while c._read(0.6):
                pass
            raw = c.buf.decode(errors='replace')
            scr = Screen(W)
            try:
                scr.feed(raw)
                got = (trim(scr.rows(grey=False)), (scr.r + 1, 0) if scr.pending else (scr.r, scr.c))
            except ValueError as e:
                got = (str(e), None)
            rows, pos = expect(W, prompt + line, len(prompt) + cursor)
            want = (trim(rows), pos)
            # every row of the line but the last must be one the terminal wrapped itself: only those are joined
            # again when a window is made wider or narrower
            hard = [r for r in range(len(want[0]) - 1) if r not in scr.soft]
            ok = got == want and not hard
            passed += ok
            print('%s: %s' % ('PASS' if ok else 'FAIL', name))
            if not ok:
                print('  expected: %r\n  actual:   %r\n  output:   %r' % (want, got, raw))
                if hard:
                    print('  rows broken by the shell instead of wrapped by the terminal: %r' % hard)
            c.buf = b''
            c.send('\x03')                          # give the line up
            c.wait(PROMPT, 30)
    finally:
        c.close()
        os.remove(disk)
    print('%d passed, %d failed, %d total' % (passed, len(cases) - passed, len(cases)))
    return 0 if passed == len(cases) else 1


if __name__ == '__main__':
    sys.exit(main())
