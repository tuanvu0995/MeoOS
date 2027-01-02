"""The archive commands: tar, gzip, gunzip, zcat, zip and unzip (docs/system/archive-commands.md)."""
import gzip
import io
import random
import tarfile
from c3test import *

A = '/tmp/arc'


def digest(vm, path):
    return vm.out('sha256sum %s' % path).split()[0]


def put(vm, path, data):
    """Write bytes into a file of the guest through the console."""
    vm.out('echo -n > %s' % path)
    for i in range(0, len(data), 48):               # a console line is short
        vm.out("echo -e -n '%s' >> %s" % (''.join('\\x%02x' % b for b in data[i:i + 48]), path))


def setup(vm):
    vm.out('rm -rf %s; mkdir -p %s/src/sub %s/src/empty' % (A, A, A))
    # every byte value, and more than one block of the library (32 KB)
    put(vm, A + '/piece', bytes(range(256)) + random.Random(3).randbytes(2000))
    vm.out('cd %s; cat piece piece piece piece > p4; cat p4 p4 p4 p4 p4 > src/noise; rm piece p4; cd /' % A)
    vm.out('seq 1 3000 > %s/src/sub/numbers.txt' % A)
    vm.out("echo 'echo hi' > %s/src/run.sh; chmod 755 %s/src/run.sh" % (A, A))
    return {f: digest(vm, '%s/src/%s' % (A, f)) for f in ('noise', 'sub/numbers.txt', 'run.sh')}


def same(vm, folder, want):
    for name, sha in want.items():
        check_eq(digest(vm, '%s/%s' % (folder, name)), sha, '%s/%s' % (folder, name))


def test_names_and_usage(vm):
    for name in ('tar', 'gzip', 'gunzip', 'zcat', 'zip', 'unzip'):
        check_eq(vm.out('which %s' % name), '/system/apps/%s\n' % name)
    check_in('unzip', vm.out('help'))
    for line in ('tar', 'tar -cf /tmp/x.tar', 'gzip -9 x', 'zip /tmp/x.zip', 'unzip'):
        st, out = vm.sh(line)
        check_eq(st, 2, line)
        check_in('usage: ', out, line)
    st, out = vm.sh('gzip /tmp/no-such-file')
    check_eq((st, out), (1, 'gzip: /tmp/no-such-file: No such file or directory\n'))


def test_tar_round_trip(vm):
    want = setup(vm)
    vm.out('cd %s; tar -czf a.tgz src; tar cf a.tar src; cd /' % A, timeout=60)
    listed = vm.out('tar -tzf %s/a.tgz' % A).split()
    check_eq(sorted(listed), ['src/', 'src/empty/', 'src/noise', 'src/run.sh', 'src/sub/', 'src/sub/numbers.txt'])
    check_eq(vm.out('tar -tf %s/a.tar' % A).split(), listed)
    vm.out('mkdir %s/out; tar -xzf %s/a.tgz -C %s/out' % (A, A, A), timeout=60)
    same(vm, A + '/out/src', want)
    check_in('empty', vm.out('ls %s/out/src' % A))
    check_in('rwxr-xr-x', vm.out('ls -l %s/out/src/run.sh' % A), 'the execute bit')
    # tar replaces what is there
    vm.out('echo changed > %s/out/src/run.sh; tar -xf %s/a.tar -C %s/out' % (A, A, A), timeout=60)
    same(vm, A + '/out/src', want)
    check_in('src/noise', vm.out('cd %s/out; tar -xvf ../a.tar; cd /' % A, timeout=60))


def test_streams(vm):
    want = setup(vm)
    vm.out('cd %s; tar -czf a.tgz src' % A, timeout=60)
    vm.out('cat a.tgz | gunzip > a.tar', timeout=60)
    check_in('src/noise', vm.out('tar -tf a.tar'))
    check_in('src/noise', vm.out('tar -czf - src | tar -tzf -', timeout=60))
    vm.out('mkdir o1 o2; tar -cf - src | tar -xf - -C o1', timeout=60)
    same(vm, 'o1/src', want)
    vm.out('cat a.tgz | tar -xzf - -C o2', timeout=60)
    same(vm, 'o2/src', want)
    vm.out('cat src/noise | gzip | gunzip > noise.1', timeout=60)
    vm.out('gzip -c src/noise > noise.gz; zcat noise.gz > noise.2; cat noise.gz | gunzip > noise.3', timeout=60)
    vm.out('gunzip < noise.gz > noise.4; gzip < src/noise > noise.gz4; tar -tzf - < a.tgz > list', timeout=60)
    vm.out('zcat noise.gz4 > noise.5', timeout=60)
    for f in ('noise.1', 'noise.2', 'noise.3', 'noise.4', 'noise.5'):
        check_eq(digest(vm, f), want['noise'], f)
    check_in('src/noise', vm.out('cat list'))
    vm.out('cd /')


def test_gzip_files(vm):
    want = setup(vm)
    vm.out('cd %s/src' % A)
    vm.out('gzip noise run.sh', timeout=60)
    check_eq(vm.out('ls | cat').split(), ['empty', 'noise.gz', 'run.sh.gz', 'sub'])
    vm.out('gunzip noise.gz run.sh.gz', timeout=60)
    same(vm, '.', want)
    check_in('rwxr-xr-x', vm.out('ls -l run.sh'), 'the execute bit')
    vm.out('gzip -k noise', timeout=60)
    st, out = vm.sh('gzip -k noise', timeout=60)
    check_eq(st, 1, 'an existing file must not be replaced')
    check_in('exists', out)
    st, out = vm.sh('gunzip noise.gz', timeout=60)
    check_eq(st, 1, 'an existing file must not be replaced')
    vm.out('gzip -kf noise; gunzip -f noise.gz', timeout=60)
    same(vm, '.', want)
    check_eq(vm.sh('gzip sub')[0], 1, 'a folder')
    check_eq(vm.sh('gunzip run.sh')[0], 1, 'no .gz suffix')
    st, out = vm.sh('zcat run.sh')
    check_eq(st, 1)
    check_in('zcat: run.sh: ', out)
    check_eq(vm.out('ls -a | cat').split(), ['.', '..', 'empty', 'noise', 'run.sh', 'sub'], 'nothing hidden is left')
    vm.out('cd /')


def test_zip_round_trip(vm):
    want = setup(vm)
    vm.out('cd %s' % A)
    vm.out('zip -r a src', timeout=60)
    listed = vm.out('unzip -l a.zip')
    check_in('src/sub/numbers.txt', listed)
    check_in('6 entries', listed)
    check_eq(vm.sh('zip -r a.zip src')[0], 1, 'an existing archive')
    check_eq(vm.sh('zip b.zip src')[0], 1, 'a folder without -r')
    vm.out('unzip a.zip -d out', timeout=60)
    same(vm, 'out/src', want)
    vm.out('echo mine > out/src/run.sh')
    st, out = vm.sh('unzip a.zip -d out', timeout=60)
    check_eq(st, 1, 'files exist')
    check_in('use -o', out)
    check_eq(vm.out('cat out/src/run.sh'), 'mine\n')
    vm.out('unzip -o a.zip -d out', timeout=60)
    same(vm, 'out/src', want)
    # the contents of the working folder, without the archive that is being written into it
    vm.out('cd src; zip -r inside.zip .', timeout=60)
    listed = vm.out('unzip -l inside.zip')
    check_in('sub/numbers.txt', listed)
    check('inside.zip' not in listed and './' not in listed, listed)
    vm.out('cd /')


def test_hostile_archive_stays_inside(vm):
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode='w', format=tarfile.USTAR_FORMAT) as t:
        for name in ('../escaped', '/tmp/arc/absolute', 'fine', 'etc/planted'):
            info = tarfile.TarInfo(name)
            info.size = 4
            t.addfile(info, io.BytesIO(b'data'))
    vm.out('rm -rf %s; mkdir -p %s/in' % (A, A))
    put(vm, A + '/bad.tgz', gzip.compress(data.getvalue(), mtime=0))
    st, out = vm.sh('tar -xzf %s/bad.tgz -C %s/in' % (A, A))
    check_eq(st, 1, 'entries were left out')
    check_in('leaves the destination', out)
    check_eq(vm.out('ls %s/in | cat' % A).split(), ['etc', 'fine'])
    check_eq(vm.sh('ls %s/escaped %s/absolute' % (A, A))[0] != 0, True, 'a file outside the destination')
    # not even root extracts into a system folder
    for folder in ('/etc', '/'):
        st, out = vm.sh('tar -xzf %s/bad.tgz -C %s' % (A, folder))
        check_eq(st, 1, folder)
        check_in('system folder', out, folder)
    check(vm.sh('ls /etc/planted')[0] != 0 and vm.sh('ls /fine')[0] != 0, 'written into a system folder')
    st, out = vm.sh('unzip %s/bad.tgz -d /etc/new' % A)
    check(st == 1 and vm.sh('ls /etc/new')[0] != 0, out)
    vm.out('rm -rf %s' % A)
