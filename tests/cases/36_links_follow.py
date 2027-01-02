"""The system calls take symbolic links as docs/system/links-design.md says: which follow, what is checked, and that a
name swapped while it is opened never leads to another file. The links are planted (c3test/links.py); the calls
are made by user/tests/linktest.c, as a program of the system and as an installed app."""
import os
from c3test import *
from c3test.links import plant
from c3test.vm import Skip

HOME = '/root'
DATA = HOME + '/.appdata/probe'                     # the data folder of the installed app "probe"
CLOSED = HOME + '/.closed'                          # hidden at the top of the home: closed to every app
APP = '/data/apps/probe/app.elf'


def _program(vm):
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    build = os.path.join(root, os.environ.get('BUILD', 'build-test'))
    path = os.path.join(build, 'user', 'apps', 'linktest.elf')
    if not os.path.exists(path):                    # built elsewhere, and only the kernel was copied back
        raise Skip('needs %s: copy it with the kernel (mac-test.sh -f)' % os.path.relpath(path, root))
    with open(path, 'rb') as f:
        return f.read()


def test_every_call_over_links(vm):
    plant(vm, HOME + '/lk',
          {'to-file': 'file', 'to-dir': 'dir', 'chain': 'to-file', 'dir/back': '../file', 'to-sub': 'dir/sub',
           'dangling': 'nothing', 'loop': 'loop2', 'loop2': 'loop', 'to-nowhere': 'made', 'to-move': 'file',
           'to-empty': 'empty', 'to-prog': 'prog'},
          {'file': 'plain\n', 'dir/inner': 'inner\n', 'dir/sub/keep': '', 'empty/keep': '', 'prog': _program(vm)})
    out = vm.out('linktest table %s/lk' % HOME)
    check_in('linktest: 0 failed', out)


def _plant_app(vm):
    plant(vm, '/data', {}, {'apps/probe/app.elf': _program(vm)})
    plant(vm, HOME, {
        '.appdata/probe/inside': 'real', '.appdata/probe/outside': CLOSED + '/file',
        '.appdata/probe/out-dir': CLOSED, '.appdata/probe/out-missing': CLOSED + '/none',
        '.appdata/probe/out-new': CLOSED + '/new', '.appdata/probe/to-shadow': '/etc/shadow',
        '.appdata/probe/x-link': CLOSED, '.appdata/probe/f-link': CLOSED + '/file',
        '.closed/back': DATA + '/real', 'outer-link': DATA + '/real',
    }, {'.appdata/probe/real': 'allowed\n', '.appdata/probe/x-dir/file': 'allowed\n',
        '.appdata/probe/f-file': 'allowed\n', '.closed/file': 'SECRET\n'})


def test_installed_app_is_judged_at_the_target(vm):
    _plant_app(vm)
    out = vm.out('%s sandbox %s' % (APP, DATA))
    check_in('linktest: 0 failed', out)
    check(vm.sh('ls %s/new %s/made' % (CLOSED, CLOSED))[0] != 0, "the app made a file in a closed folder")


def test_swapped_names_never_open_another_file(vm):
    vm.out('linktest swap %s &' % DATA)
    out = vm.out('%s race %s' % (APP, DATA), timeout=300)
    vm.out('touch %s/stop' % DATA)
    check_in('linktest: 0 failed', out)


def test_a_held_folder_that_is_moved_away(vm):
    vm.out('mkdir %s/mov; echo allowed > %s/mov/file; rm -f %s/ready %s/go' % ((DATA,) * 4))
    vm.out('%s held %s > /root/held.log &' % (APP, DATA))
    vm.out('i=0; while [ ! -e %s/ready ] && [ $i -lt 100 ]; do sleep 1; i=$((i+1)); done; test -e %s/ready' % (DATA, DATA),
           timeout=120)
    vm.out('mv %s/mov %s/mov; touch %s/go' % (DATA, CLOSED, DATA))
    vm.out('i=0; while [ $i -lt 90 ]; do if grep failed /root/held.log; then i=90; else sleep 1; i=$((i+1)); fi; done', timeout=120)
    check_in('linktest: 0 failed', vm.out('cat /root/held.log'))


def test_the_shell_makes_links(vm):
    vm.out('rm -f /root/ln-file /root/ln-link; echo through > /root/ln-file')
    vm.out('ln -s ln-file /root/ln-link')
    check_in('through', vm.out('cat /root/ln-link'))
    check_in('-> ln-file', vm.out('ls -l /root/ln-link'))
    check(vm.sh('ln -s ln-file /root/ln-link')[0] != 0, "ln -s over a taken name succeeded")
    vm.out('rm /root/ln-link /root/ln-file')
