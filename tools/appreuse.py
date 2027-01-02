#!/usr/bin/env python3
"""Reuse the system programs of an earlier build, only when they are what this tree would build.

usage: appreuse.py write --build <dir> --options <text> --newest <stamp> --program <name>...
       appreuse.py check --from <dir> --to <dir> --options <text>

`write` runs at the end of a full build and records in <dir>/apps.manifest what the programs in <dir>/sysimg were
made of: the build options, every source file they read, the trees in which a new file changes the programs, and
the programs themselves. `check` compares all of that with the current tree. If nothing differs it copies the
programs to <to> and prints "ok <name>..."; otherwise it says what differs and fails.

The sources come from the dependency files of the compilers (GCC -MMD, cargo's dep-info), so a header that only the
kernel includes does not count. Both commands run in the root of the checkout. docs/development/build.md."""
import argparse
import hashlib
import json
import os
import sys

MANIFEST = 'apps.manifest'
# Every file of these counts, also a new one that no dependency file names yet.
TREES = ['rust', 'user', 'data/ca']
# Files that decide how programs are built and that no dependency file names.
EXTRA = ['tools/apps.mk', 'tools/genapps.py']
SKIPPED_DIRS = {'target', '__pycache__', '.git'}


def digest(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def tree_files(top):
    found = []
    for folder, dirs, files in os.walk(top):
        dirs[:] = sorted(d for d in dirs if d not in SKIPPED_DIRS)
        found += [os.path.join(folder, f) for f in sorted(files) if f != '.DS_Store']
    return found


def dep_paths(dep_file):
    """The prerequisites named in a dependency file, as written there."""
    with open(dep_file, encoding='utf-8') as f:
        text = f.read().replace('\\\n', ' ')
    paths = []
    for line in text.splitlines():
        if line.startswith('#') or ': ' not in line:
            continue
        rest = line.split(': ', 1)[1].replace('\\ ', '\0')
        paths += [p.replace('\0', ' ') for p in rest.split()]
    return paths


def dep_files(build):
    found = []
    for folder, _, files in os.walk(os.path.join(build, 'user')):
        found += [os.path.join(folder, f) for f in files if f.endswith('.d')]
    for cargo in ('rust', 'rust-crates'):
        top = os.path.join(build, cargo)
        for target in os.listdir(top) if os.path.isdir(top) else []:
            release = os.path.join(top, target, 'release')
            if os.path.isdir(release):
                found += [os.path.join(release, f) for f in os.listdir(release) if f.endswith('.d')]
    return found


def sources(build, root):
    """Every file of the checkout the programs were made of, relative to it."""
    build = os.path.realpath(build)
    wanted = set()
    for top in TREES:
        wanted.update(tree_files(top))
    wanted.update(EXTRA)
    for dep_file in dep_files(build):
        for path in dep_paths(dep_file):
            real = os.path.realpath(path)
            # outside the checkout: the toolchain and cargo's registry (pinned by Cargo.lock);
            # inside the build directory: generated files, made from sources that are listed
            if not real.startswith(root + os.sep) or real.startswith(build + os.sep):
                continue
            rel = os.path.relpath(real, root)
            wanted.update(tree_files(rel) if os.path.isdir(rel) else [rel])
    # the features of a vendored crate are in its Cargo.toml, which dep-info does not name
    wanted.update(p for p in tree_files('third_party') if os.path.basename(p) == 'Cargo.toml')
    return sorted(wanted)


def write(args):
    root = os.path.realpath('.')
    manifest = os.path.join(args.build, MANIFEST)
    files = sources(args.build, root)
    started = os.stat(args.newest).st_mtime
    late = [p for p in files if os.path.exists(p) and os.stat(p).st_mtime > started]
    if late:
        # a file saved while the programs were being built may not be in them: record nothing
        if os.path.exists(manifest):
            os.remove(manifest)
        print('apps.manifest: not written, %s changed during the build' % late[0], file=sys.stderr)
        return 0
    content = {
        'options': args.options,
        'trees': {top: tree_files(top) for top in TREES},
        'sources': {p: digest(p) for p in files if os.path.exists(p)},
        'programs': {n: digest(os.path.join(args.build, 'sysimg', n + '.elf')) for n in args.program},
        'order': args.program,
    }
    text = json.dumps(content, indent=1, sort_keys=True) + '\n'
    if not os.path.exists(manifest) or open(manifest, encoding='utf-8').read() != text:
        with open(manifest + '.tmp', 'w', encoding='utf-8') as f:
            f.write(text)
        os.replace(manifest + '.tmp', manifest)
    return 0


def differences(content, options, source_dir):
    if content['options'] != options:
        yield 'build options differ:\n    built with %s\n    asked for  %s' % (content['options'], options)
    for top, listed in content['trees'].items():
        for path in sorted(set(tree_files(top)) ^ set(listed)):
            yield 'added or removed: %s' % path
    for path, expected in content['sources'].items():
        if not os.path.isfile(path) or digest(path) != expected:
            yield 'changed: %s' % path
    for name, expected in content['programs'].items():
        elf = os.path.join(source_dir, 'sysimg', name + '.elf')
        if not os.path.isfile(elf) or digest(elf) != expected:
            yield 'not the program that was recorded: %s' % elf


def check(args):
    manifest = os.path.join(args.source, MANIFEST)
    if not os.path.isfile(manifest):
        print('APPS_FROM: %s has no %s: it needs one full build without ONLY=' % (args.source, MANIFEST),
              file=sys.stderr)
        return 1
    with open(manifest, encoding='utf-8') as f:
        content = json.load(f)
    found = list(differences(content, args.options, args.source))
    if found:
        print('APPS_FROM: the programs of %s do not match this tree, build without APPS_FROM=' % args.source,
              file=sys.stderr)
        for line in found[:5]:
            print('  ' + line, file=sys.stderr)
        if len(found) > 5:
            print('  and %d more' % (len(found) - 5), file=sys.stderr)
        return 1
    os.makedirs(args.to, exist_ok=True)
    for name in content['order']:
        with open(os.path.join(args.source, 'sysimg', name + '.elf'), 'rb') as f:
            data = f.read()
        out = os.path.join(args.to, name + '.elf')
        # left alone when it is the same, so that the kernel is not linked again for nothing
        if os.path.exists(out):
            with open(out, 'rb') as f:
                if f.read() == data:
                    continue
        with open(out, 'wb') as f:
            f.write(data)
    print('ok ' + ' '.join(content['order']))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    w = commands.add_parser('write')
    w.add_argument('--build', required=True)
    w.add_argument('--options', required=True)
    w.add_argument('--newest', required=True)
    w.add_argument('--program', nargs='*', default=[])
    c = commands.add_parser('check')
    c.add_argument('--from', dest='source', required=True)
    c.add_argument('--to', required=True)
    c.add_argument('--options', required=True)
    args = parser.parse_args()
    return write(args) if args.command == 'write' else check(args)


if __name__ == '__main__':
    sys.exit(main())
