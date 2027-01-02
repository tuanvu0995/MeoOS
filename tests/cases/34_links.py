"""Symbolic links put on the disk by a host (docs/system/links-design.md). The system creates none, so the test stops
the machine and plants them (c3test/links.py)."""
import re
from c3test import *
from c3test.links import plant


def test_link_is_reported_as_itself(vm):
    plant(vm, '/root/links', {'to-file': 'plain.txt', 'to-dir': '/etc', 'dangling': '/nowhere'},
          {'plain.txt': 'content\n'})
    listing = vm.out('ls -l /root/links')
    for name, size in (('to-file', 9), ('to-dir', 4), ('dangling', 8)):
        check(re.search(r'(?m)^lrwxrwxrwx .* %d .*%s' % (size, name), listing), "%s is not listed as a link" % name)
    check_in('symbolic link', vm.out('stat /root/links/to-file'))
    for name, kind in (('plain.txt', 8), ('to-file', 10)):       # DT_REG, DT_LNK
        m = re.search(r'd_ino (\d+) st_ino (\d+) d_type (\d+)', vm.out('chello inode /root/links ' + name))
        check(m and m.group(1) == m.group(2) and int(m.group(1)) > 1 and int(m.group(3)) == kind,
              "%s: the folder and stat disagree: %s" % (name, m and m.group(0)))


def test_commands_follow_links_as_programs_do(vm):
    check_eq(vm.out('cat /root/links/to-file').strip(), 'content')
    check_in('passwd', vm.out('ls /root/links/to-dir/'))
    check_in('passwd', vm.out('ls /root/links/to-dir'))
    check_in('root:', vm.out('cat /root/links/to-dir/passwd'))
    check_in('-> /etc', vm.out('ls -l /root/links/to-dir'))
    check_in('-> plain.txt', vm.out('stat /root/links/to-file'))
    for expr in ('-L /root/links/to-file', '-f /root/links/to-file', '-d /root/links/to-dir', '-L /root/links/dangling'):
        check_eq(vm.sh('test ' + expr)[0], 0, "test %s" % expr)
    check(vm.sh('test -e /root/links/dangling')[0] != 0, "a link that leads nowhere exists")
    # ".." behind a link is the real parent for a command, and the text for cd
    check_in('passwd', vm.out('ls /root/links/to-dir/../etc'))
    vm.out('cd /root/links/to-dir/..')
    check_eq(vm.out('pwd').strip(), '/root/links')
    vm.out('cd /root/links/to-dir')
    check_eq(vm.out('pwd').strip(), '/etc')
    vm.out('cd /root')
    # a link that leads nowhere: writing through it makes its target
    vm.out('echo x > /root/links/dangling')
    check_eq(vm.out('cat /nowhere').strip(), 'x')
    vm.out('rm /nowhere')
    vm.out('chmod 600 /root/links/to-file')
    check_in('-rw-------', vm.out('ls -l /root/links/plain.txt'))
    for cmd in ('rm -r /root/links/to-dir/', 'rm -r /root/links/to-dir/.', 'rm -r /root/links/to-dir/..',
                'rm -rf /root/links/to-dir/./', 'rmdir /root/links/to-dir/.', 'mv /root/links/to-dir/. /root/moved',
                'mv /root/links/to-dir/.. /root/moved'):
        check(vm.sh(cmd)[0] != 0, "%r succeeded" % cmd)
    check_in('plain.txt', vm.out('ls /root/links'))
    check(vm.sh('test -e /root/moved')[0] != 0, "a refused mv moved something")
    vm.out('cat /etc/passwd')


def test_nothing_is_written_or_removed_beside_what_was_named(vm):
    vm.out('mkdir -p /root/w/t /root/w/src /root/w/away /root/w/d; cd /root/w')
    vm.out('echo keep > ta; echo keep > .a; echo x > t/a; echo new > src/f; echo old > away/f')
    vm.out('find t/ -delete')
    check_eq(vm.out('cat ta').strip(), 'keep')
    vm.out('mkdir t; echo x > t/a; find ./ -name a -delete')
    check_eq(vm.out('cat .a').strip(), 'keep')
    # d/src is a link to a folder: cp -r does not write into it
    vm.out('cd /root')
    plant(vm, '/root/w', {'d/src': '../away', 'to-work': 'd', 'packed.link': 'packed.gz'})
    vm.out('cd /root/w')
    check(vm.sh('cp -r src d/')[0] != 0, "cp -r went into a link at the destination")
    check_eq(vm.out('cat away/f').strip(), 'old')
    vm.out('echo text > packed; gzip packed')
    check_eq(vm.out('zcat packed.link').strip(), 'text')
    vm.out('zip -r z.zip src; unzip -d to-work/new z.zip')
    check_eq(vm.out('cat d/new/src/f').strip(), 'new')
    vm.out('cd /root; rm -r /root/w')


def _files(vm, top):
    """{path: digest} of every file below top, and every other name there"""
    names = vm.out('cd %s; find . ! -type f' % top).split()
    sums = vm.out('cd %s; find . -type f -exec sha256sum {} +' % top).split('\n')
    found = {line.split()[1]: line.split()[0] for line in sums if line.strip()}
    found.update({name: '' for name in names})
    return found


def test_every_file_beside_the_chosen_one_is_unchanged(vm):
    top = '/root/n'
    vm.out('mkdir -p %s/t/sub %s/away %s/work' % (top, top, top))
    for name in ('t/a', 't/sub/b', 'ta', 'tsub', '.a', 'a', 'away/kept', 'work/w'):
        vm.out('echo %s > %s/%s' % (name, top, name))
    plant(vm, top, {'t/out': '../away', 'to-t': 't', 'to-a': 'a'})
    before = _files(vm, top)

    def only(cmd, *gone):
        vm.out('cd %s; %s; cd /root' % (top, cmd))
        for name in gone:
            for path in [p for p in before if p == name or p.startswith(name + '/')]:
                del before[path]
        check_eq(_files(vm, top), before, cmd)

    for cmd in ('rm -r to-t/', 'rm -r to-t/.', 'rm -r t/out/..', 'mv to-t/. moved', 'rmdir to-t/.'):
        check(vm.sh('cd %s; %s' % (top, cmd))[0] != 0, "%r succeeded" % cmd)
        vm.out('cd /root')
        check_eq(_files(vm, top), before, cmd)
    only('rm to-a', './to-a')
    only('rm to-t', './to-t')
    only('rm -r t/out', './t/out')
    only('find t/ -name b -delete', './t/sub/b')
    only('find ./work/ -delete', './work')
    only('rm -r t', './t')


def test_copy_rename_remove_act_on_the_link(vm):
    status, out = vm.sh('cp -r /root/links /root/copy')
    check(status != 0, "a tree with links was copied without a word")
    check_in('not copied', out)
    check_eq(vm.out('cat /root/copy/plain.txt').strip(), 'content')
    vm.out('mv /root/links/to-file /root/links/moved')
    check_in('-> plain.txt', vm.out('ls -l /root/links/moved'))
    vm.out('rm /root/links/moved')
    check_eq(vm.out('cat /root/links/plain.txt').strip(), 'content')
    vm.out('rm -r /root/links')
    vm.out('cat /etc/passwd')                       # removing a tree with a link to /etc left /etc alone
