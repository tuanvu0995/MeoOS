#!/usr/bin/env python3
"""Throughput of the shell's data commands on large files, measured inside QEMU.

    tests/shell-perf.py prepare [--kernel build-arm64/c3os.elf] [--sizes 1,10,50]
        boots the kernel on a fresh disk and creates the test files /tmp/f1, /tmp/f10, ... (N MB of text:
        61-byte lines of random hex digits, made with `head -c N /dev/random | xxd -p`; the larger files
        repeat the first megabyte, so they have many duplicate lines).
    tests/shell-perf.py run --kernel K [--base K0] [--label NAME] [--sizes 1,10,50] [--repeat 3] [--old]
        runs the commands on a copy of the prepared disk and prints a Markdown table.
        --base K0: also measure the older kernel K0, on its own copy of the disk. The two systems take
        turns command by command, so both see the same load on the host, and the table gets a speedup
        column. Command forms the old shell did not have are skipped for it.
        --old: K itself is an older kernel (skip those forms).

Times are wall-clock seconds on the host from sending the command line to the return of the prompt
(best of --repeat runs), so they include about 60 ms of console overhead (the harness waits 50 ms to see that the prompt is final). QEMU emulates the CPU
(TCG), so the numbers only compare runs on the same machine; other load on the host adds noise. The
last line of the report says how far the slowest repeat of a command was from its best one.
"""
import argparse, os, shutil, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_console import Console

WORK = os.environ.get('PERF_DIR', 'build-arm64/perf')
BASE = os.path.join(WORK, 'data.img')
DISK_MB = 256

# (name, command with {f} = the test file, works on the old shell?, writes a file to remove afterwards)
TESTS = [
    ('cat > /dev/null',        'cat {f} > /dev/null',                 True,  None),
    ('wc',                     'wc {f}',                              True,  None),
    ('wc -l',                  'wc -l {f}',                           True,  None),
    ('grep -c (fixed text)',   'grep -c abcd {f}',                    True,  None),
    ('grep -ci',               'grep -ci ABCD {f}',                   True,  None),
    ('grep -c (regex)',        'grep -c "^[0-9]*a.*f$" {f}',          False, None),
    ('head -n 1000',           'head -n 1000 {f} > /dev/null',        True,  None),
    ('tail -n 5',              'tail -n 5 {f} > /dev/null',           True,  None),
    ('cut -c1-8',              'cut -c1-8 {f} > /dev/null',           False, None),
    ('tr a-f A-F',             'tr a-f A-F < {f} > /dev/null',        False, None),
    ('cat | wc -l',            'cat {f} | wc -l',                     True,  None),
    ('cat | cat | cat | wc -l', 'cat {f} | cat | cat | wc -l',        True,  None),
    ('sort -u | wc -l',        'sort -u {f} | wc -l',                 True,  None),
    ('sort > file',            'sort {f} > /tmp/out',                 True,  '/tmp/out'),
    ('cp',                     'cp {f} /tmp/out',                     True,  '/tmp/out'),
]


def prepare(args):
    os.makedirs(WORK, exist_ok=True)
    if os.path.exists(BASE):
        os.remove(BASE)
    c = Console(args.kernel, BASE, disk_mb=DISK_MB, log=os.path.join(WORK, 'prepare.log'))
    try:
        c.login()
        c.run('cd /tmp')
        c.run('head -c 491520 /dev/random | xxd -p > f1', 120)
        prev, made = 1, 'f1'
        for mb in args.sizes:
            if mb == 1:
                continue
            n = mb // prev
            c.run('cat %s > f%d' % (' '.join([made] * n), mb), 900)
            prev, made = mb, 'f%d' % mb
        out, _ = c.run('ls -l /tmp; wc -l /tmp/f*; df', 300)
        print(out)
    finally:
        c.close()


def measure(c, cmd, mb, cleanup, timeout):
    """One timed run. Returns (seconds, None) or (None, why it does not count)."""
    try:
        out, dt = c.run(cmd.format(f='/tmp/f%d' % mb), timeout)
    except TimeoutError:
        c.send('\x03'); time.sleep(2); c.buf = b''; c.send('\r'); c.run('true', 600)
        return None, 'more than %d s' % timeout
    low = out.lower()
    if any(w in low for w in ('too large', 'too many', 'usage:', 'error', 'not supported', 'not found')):
        return None, 'fails: ' + out.strip().splitlines()[-1][:60]
    if cleanup:
        c.run('rm -f ' + cleanup, 300)
    return dt, None


def cell(c):
    return c if isinstance(c, str) else '%.2f s (%.1f MB/s)' % (c[0], c[1] / 1048576 / c[0])


def run(args):
    """Measure --kernel, and next to it --base when given. The two systems run side by side, each on its
    own copy of the disk, and take turns command by command, so both see the same load on the host."""
    names = ['base', args.label] if args.base else [args.label]
    kernels = [args.base, args.kernel] if args.base else [args.kernel]
    disks, cons = [], []
    rows, spreads = [], []
    try:
        for name, kernel in zip(names, kernels):
            disk = os.path.join(WORK, 'run-%s.img' % name)
            shutil.copyfile(BASE, disk)
            disks.append(disk)
            cons.append(Console(kernel, disk, disk_mb=DISK_MB, log=os.path.join(WORK, 'run-%s.log' % name)))
        for c in cons:
            c.login()
        sizes = {}
        for mb in args.sizes:
            out, _ = cons[-1].run('wc /tmp/f%d' % mb, 900)
            lines, _, nbytes = out.split()[:3]
            sizes[mb] = (int(lines), int(nbytes))
        for name, cmd, old_ok, cleanup in TESTS:
            cells = [[] for _ in cons]
            refused = [''] * len(cons)
            if cmd.startswith('sort'):                      # its error message would vanish in the pipe or file
                for k, c in enumerate(cons):
                    out, _ = c.run('sort /tmp/f%d | head -c 80' % args.sizes[0], args.timeout)
                    if 'sort:' in out:
                        refused[k] = 'fails: ' + out.strip().splitlines()[-1][:60]
            for mb in args.sizes:
                best, worst, note = [None] * len(cons), [0] * len(cons), [''] * len(cons)
                for k in range(len(cons)):
                    if (args.old or (args.base and k == 0)) and not old_ok:
                        note[k] = 'not available'
                    elif refused[k]:
                        note[k] = refused[k]
                for _ in range(args.repeat):
                    for k, c in enumerate(cons):
                        if note[k]:
                            continue
                        dt, why = measure(c, cmd, mb, cleanup, args.timeout)
                        if why:
                            note[k] = why
                            continue
                        best[k] = dt if best[k] is None else min(best[k], dt)
                        worst[k] = max(worst[k], dt)
                for k, c in enumerate(cons):
                    if cleanup:
                        c.run('rm -f ' + cleanup, 300)
                    cells[k].append(note[k] if note[k] else (best[k], sizes[mb][1]))
                    if not note[k] and worst[k] > best[k] and best[k] >= 0.5:  # short runs: mostly the console
                        spreads.append((worst[k] - best[k]) / best[k] * 100)
            rows.append((cmd, cells))
    finally:
        for c in cons:
            c.close()
        for d in disks:
            os.remove(d)
    print('\n### %s\n' % ' and '.join(names))
    print('Files: ' + ', '.join('%d MB = %d bytes, %d lines' % (mb, sizes[mb][1], sizes[mb][0]) for mb in args.sizes) + '\n')
    head = ['%d MB %s' % (mb, n) if args.base else '%d MB' % mb for mb in args.sizes for n in names]
    if args.base:
        head += ['%d MB speedup' % mb for mb in args.sizes]
    print('| Command | ' + ' | '.join(head) + ' |')
    print('|---|' + '---|' * len(head))
    for cmd, cells in rows:
        txt = [cell(cells[k][i]) for i in range(len(args.sizes)) for k in range(len(cons))]
        if args.base:
            for i in range(len(args.sizes)):
                a, b = cells[0][i], cells[1][i]
                txt.append('-' if isinstance(a, str) or isinstance(b, str) else '%.1fx' % (a[0] / b[0]))
        print('| `%s` | ' % cmd.format(f='F').replace('|', '\\|') + ' | '.join(txt) + ' |')
    if spreads:
        spreads.sort()
        print('\nSlowest repeat compared with the best one, for the commands that took 0.5 s or more: '
              'median +%.0f%%, largest +%.0f%% (%d measurements)' % (spreads[len(spreads) // 2], spreads[-1], len(spreads)))


ap = argparse.ArgumentParser()
ap.add_argument('mode', choices=['prepare', 'run'])
ap.add_argument('--kernel', default='build-arm64/c3os.elf')
ap.add_argument('--label', default='current')
ap.add_argument('--sizes', default='1,10,50', type=lambda s: [int(x) for x in s.split(',')])
ap.add_argument('--repeat', default=3, type=int)
ap.add_argument('--timeout', default=900, type=int)
ap.add_argument('--old', action='store_true')
ap.add_argument('--base', help='kernel of the system to compare with (measured in turns with --kernel)')
a = ap.parse_args()
prepare(a) if a.mode == 'prepare' else run(a)
