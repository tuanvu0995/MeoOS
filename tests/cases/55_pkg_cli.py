"""The terminal's package and update commands (docs/packages/packages.md, "Stable CLI"; docs/system/updates.md).

The sample rust/pkg-samples/hello-pkg is built on this computer and put into /data/inbox of the machine's disk.
Root installs and removes it; an ordinary user, bob, is asked for an administrator on the terminal first. The
repository part of `pkg` is handed to the Software program; with no repositories added it has nothing to offer.
"""
import os
import re
import subprocess
import time

from c3test import *
from c3test.links import plant

BOOT = False                    # the setup boots the machine itself, after building the package

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FILE = '/data/inbox/hello-pkg.c3pkg'
ADMIN, ADMIN_PW = 'ada', 'ada-password-1'
BOB_PW = 'bob-password-1'


def _passwd(vm, user, password):
    m = vm.mark()
    vm.send('passwd %s\r' % user)
    vm.expect(r'New password: ', 10, mark=m)
    vm.send(password + '\r')
    vm.expect(r'Retype new password: ', 10, mark=m)
    vm.send(password + '\r')
    vm.expect(r'password updated successfully', 30, mark=m)


def _line(vm, text):
    vm.type(text)
    vm.key('ret')


def _asked(vm, command, password, n):
    """As bob in the Terminal: a command that asks for an administrator on its terminal. Returns (status, output),
    read from the file the command wrote."""
    out = '/home/bob/out%d' % n
    _line(vm, '%s > %s 2>&1; echo "@@$?" >> %s' % (command, out, out))
    time.sleep(1.0)                                     # the kernel's prompt: name, then password
    _line(vm, ADMIN)
    time.sleep(0.5)
    _line(vm, password)
    text = wait_for(lambda: '@@' in vm.sh('cat %s' % out)[1] and vm.out('cat %s' % out), 60,
                    what="%r to end in the Terminal" % command)
    return int(re.search(r'@@(\d+)', text).group(1)), text


def _listed(vm):
    return [l.split()[0] for l in vm.out('pkg list').split('\n') if l.strip()]


def test_setup(vm):
    build = os.path.dirname(os.path.abspath(vm.kernel))
    r = subprocess.run(['make', 'SOC=' + vm.arch.SOC, 'BUILD=' + build, 'pkg', 'APP=hello-pkg'], cwd=ROOT,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    check(r.returncode == 0, "building the sample failed:\n" + r.stdout[-3000:])
    with open(os.path.join(build, 'pkgs', 'hello-pkg.c3pkg'), 'rb') as f:
        package = f.read()
    vm.boot(fresh_disk=True, timeout=90)
    plant(vm, '/data/inbox', {}, files={'hello-pkg.c3pkg': package})
    vm.out('useradd %s; useradd bob' % ADMIN)
    _passwd(vm, ADMIN, ADMIN_PW)
    _passwd(vm, 'bob', BOB_PW)
    vm.out('admin add %s' % ADMIN)
    vm.sign_in()                    # the Terminal needs the desktop


test_setup.timeout = 600


def test_root_installs_lists_and_removes(vm):
    check('hello-pkg' not in _listed(vm), "not installed at first")
    out = vm.out('pkg install %s' % FILE, 60)
    check(re.search(r'installed hello-pkg 1\.0\.0 \(Hello Package\)', out), "the install's last line: %r" % out)
    check_in('hello-pkg', _listed(vm), "the list after the install")
    check_in('Hello Package', vm.out('pkg info hello-pkg'), "pkg info")
    check_in('removed hello-pkg', vm.out('pkg remove hello-pkg'), "the remove")
    check('hello-pkg' not in _listed(vm), "the list after the remove")
    vm.sh('pkg remove hello-pkg', ok=False)
    vm.sh('pkg info hello-pkg', ok=False)


def test_a_user_needs_an_administrator(vm):
    """On a program's terminal; on the console the kernel lets root alone install and remove."""
    m = vm.mark()
    vm.send('su - bob\r')
    vm.expect(r'\$ ', 10, mark=m, what="bob's prompt on the console")
    try:
        vm.sh('pkg install %s' % FILE, 30, ok=False)
    finally:
        m = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 10, mark=m, what="root's prompt")
    vm.launch('terminal', 'Terminal')
    time.sleep(0.8)                                     # the shell in it needs a moment before it reads keys
    _line(vm, 'su - bob')
    time.sleep(0.8)
    # the Terminal's shell runs as root or as the desktop's account; only the latter is asked for bob's password,
    # so for root the line is a command that is not found
    _line(vm, BOB_PW)
    time.sleep(0.5)
    status, out = _asked(vm, 'pkg install %s' % FILE, 'not-the-password', 1)
    check(status == 1 and 'hello-pkg' not in _listed(vm), "a wrong password installs nothing: %r" % out)
    time.sleep(1.5)                                     # the wait after a wrong password
    status, out = _asked(vm, 'pkg install %s' % FILE, ADMIN_PW, 2)
    check(status == 0 and 'installed hello-pkg' in out, "installed with the approval: %r" % out)
    check_in('hello-pkg', _listed(vm), "the list")
    status, out = _asked(vm, 'pkg remove hello-pkg', ADMIN_PW, 3)
    check(status == 0 and 'removed hello-pkg' in out, "removed with the approval: %r" % out)
    check('hello-pkg' not in _listed(vm), "the list after the remove")


test_a_user_needs_an_administrator.timeout = 120


def test_repositories_are_handed_to_software(vm):
    check_in('no repositories added', vm.out('pkg repo', 30), "pkg repo")
    check_eq(vm.out('pkg search hello', 30).strip(), '', "nothing offered")
    status, out = vm.sh('pkg install hello-pkg', 30)
    check(status == 1 and 'no repository offers it' in out, "an id that no repository offers: %r" % out)
    check(vm.sh('pkg frobnicate')[0] != 0, "an unknown subcommand fails")


def test_update_status_and_check(vm):
    status, out = vm.sh('update status')
    check_eq(status, 0, "update status")
    status, out = vm.sh('update check')
    if 'does not run from an A/B slot' in out:
        check_eq(status, 1, "update check without slots")
        vm.note('no A/B slots in this image: update check says so')
    else:
        check(status == 0 and 'running: version' in out, "update check: %r" % out)
        check_in('no newer update', out, "no images in /var/upd")
    status, out = vm.sh('update apply')
    check_eq(status, 1, "update apply without an image")
