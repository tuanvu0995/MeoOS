"""The Archiver app (docs/apps/archiver.md): its two command lines and its window."""
from c3test import *

A = '/root/arch'


def names(vm, folder=A):
    """The entries of a folder, sorted; names may have spaces."""
    lines = vm.sh('ls -a %s | cat' % folder)[1].split('\n')
    return sorted(line for line in lines if line not in ('', '.', '..'))


def becomes(vm, want):
    """The folder ends up with exactly these entries, and the Archiver has ended."""
    wait_for(lambda: names(vm) == want and 'archiver' not in vm.out('cat /proc/procs'), 20,
             what='the entries %r, got %r' % (want, names(vm)))


def setup(vm):
    vm.out('cd /; rm -rf %s; mkdir -p %s/src/sub' % (A, A))
    vm.out('cd %s; echo one > src/a.txt; echo two > src/sub/b.txt; zip -r -q src.zip src; rm -r src; cd /' % A)


def run(vm, line):
    vm.out('archiver %s &' % line)


def test_extract_and_compress_without_a_window(vm):
    vm.need_hooks()
    setup(vm)
    run(vm, 'extract %s/src.zip' % A)
    becomes(vm, ['src', 'src.zip'])
    check_eq(vm.out('cat %s/src/sub/b.txt' % A), 'two\n')
    check(vm.window('Archiver') is None, 'a quick job shows no window')
    # a name that is taken gets a number
    run(vm, 'extract %s/src.zip' % A)
    becomes(vm, ['src', 'src 2', 'src.zip'])
    run(vm, 'compress %s/src' % A)
    becomes(vm, ['src', 'src 2', 'src 2.zip', 'src.zip'])
    vm.out('cd %s; mkdir other; touch x y; cd /' % A)
    run(vm, 'compress %s/x %s/y' % (A, A))
    becomes(vm, ['Archive.zip', 'other', 'src', 'src 2', 'src 2.zip', 'src.zip', 'x', 'y'])


def test_messages(vm):
    vm.need_hooks()
    setup(vm)
    vm.out('echo nothing > %s/bad.zip' % A)
    run(vm, 'extract %s/bad.zip' % A)
    vm.wait_window('Archiver')
    vm.wait_text('Could not extract bad.zip')
    vm.wait_text('This is not an archive.')
    vm.key('ret')
    vm.wait_no_window('Archiver')
    # not even root extracts into a system folder
    vm.out('cp %s/src.zip /etc/src.zip' % A)
    run(vm, 'extract /etc/src.zip')
    vm.wait_text('The folder belongs to the system.')
    vm.click_text('OK', vm.window('Archiver'))
    vm.wait_no_window('Archiver')
    check(vm.sh('ls /etc/src')[0] != 0, 'extracted into /etc')
    vm.out('rm /etc/src.zip')


def test_leftovers_are_removed(vm):
    vm.need_hooks()
    setup(vm)
    # hidden files and folders of processes that are not running
    vm.out('mkdir %s/.extract-60; touch %s/.compress-61' % (A, A))
    run(vm, 'extract %s/src.zip' % A)
    becomes(vm, ['src', 'src.zip'])


def test_window_lists_and_extracts(vm):
    vm.need_hooks()
    setup(vm)
    run(vm, '%s/src.zip' % A)
    win = vm.wait_window('src.zip')
    vm.wait_text('1 item', win)
    vm.click_text('src', win, double=True)
    vm.wait_text('a.txt', win)
    vm.wait_text('2 items', win)
    # the chosen file only
    vm.click_text('a.txt', win)
    vm.wait_text('1 selected', win, exact=False)
    vm.click_text('Extract', win)
    wait_for(lambda: names(vm) == ['a.txt', 'src.zip'], 15, what='the chosen file')
    vm.click_text('Extract all', win)
    wait_for(lambda: 'src' in names(vm), 15, what='the extracted folder')
    check_eq(vm.out('cat %s/src/sub/b.txt' % A), 'two\n')
    vm.close_window(win)
    becomes(vm, ['a.txt', 'src', 'src.zip'])


def test_cancel_removes_what_was_written(vm):
    vm.need_hooks()
    # Cancel has to arrive while the job still runs, on any computer: its window opens after a second, and finding
    # and clicking the button takes more. So the job writes 3 GB (a gzip file of 30 members of 100 MB, one stream),
    # since 200 MB can be extracted before the window is due. The disk of its own has room for all of it.
    vm.disk_mb = 4096
    vm.boot(fresh_disk=True)
    vm.out('mkdir -p %s' % A)
    vm.out('cd %s; head -c 100000000 /dev/zero | gzip > one.gz; echo mine > big; cd /' % A, timeout=600)
    vm.out('cd %s; for i in 1 2 3; do cat one.gz one.gz one.gz one.gz one.gz one.gz one.gz one.gz one.gz one.gz >> big.gz;'
           ' done; rm one.gz; cd /' % A)
    run(vm, 'extract %s/big.gz' % A)
    win = vm.wait_window('Archiver', timeout=30)
    # something has been written, under a hidden name
    check([n for n in names(vm) if n.startswith('.extract-')], 'nothing was being extracted')
    vm.click_text('Cancel', win)
    becomes(vm, ['big', 'big.gz'])
    check_eq(vm.out('cat %s/big' % A), 'mine\n')
    vm.out('rm -rf %s' % A)
