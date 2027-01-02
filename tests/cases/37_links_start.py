"""A program that is started through a link is the program the link leads to: its app, its helpers, what counts
as installed code and the dynamic linker it names are all judged there (docs/system/links-design.md). The links are
planted (c3test/links.py); user/tests/linktest.c starts, maps and reports."""
import os
import struct
from c3test import *
from c3test.links import plant
from c3test.vm import Skip

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DATA = '/root/.appdata/probe'                       # the data folder of the installed app "probe"
APP = '/data/apps/probe/app.elf'


def _elf(name):
    build = os.path.join(ROOT, os.environ.get('BUILD', 'build-test'))
    path = os.path.join(build, 'user', 'apps', name + '.elf')
    if not os.path.exists(path):
        raise Skip('needs %s' % os.path.relpath(path, ROOT))
    with open(path, 'rb') as f:
        return f.read()


def _with_linker(program, linker):
    """The program, naming `linker` as its dynamic linker: a program header it can do without becomes PT_INTERP."""
    phoff, phnum = struct.unpack_from('<Q', program, 32)[0], struct.unpack_from('<H', program, 56)[0]
    spare = next(at for at in (phoff + 56 * i for i in range(phnum))
                 if struct.unpack_from('<I', program, at)[0] in (4, 0x6474e551))        # PT_NOTE, PT_GNU_STACK
    name = linker.encode() + b'\0'
    header = struct.pack('<IIQQQQQQ', 3, 4, len(program), 0, 0, len(name), len(name), 1)
    return program[:spare] + header + program[spare + 56:] + name


def _plant(vm):
    test, linker = _elf('linktest'), _elf('pietest')
    plant(vm, '/data/apps', {
        'probe/code-link': DATA + '/code',
        'probe/libexec/outside': DATA + '/copy',
        'interp-bad/ld': '/root/.appdata/interp-bad/ld',
        'interp-good/ld': 'real-ld',
    }, {
        'probe/app.elf': test, 'probe/libexec/helper': test,
        'interp-bad/app.elf': _with_linker(test, '/data/apps/interp-bad/ld'),
        'interp-good/app.elf': _with_linker(test, '/data/apps/interp-good/ld'), 'interp-good/real-ld': linker,
    })
    plant(vm, '/root', {
        'lk/to-app': APP,
        'lk/ld-link': 'ld', 'lk/ld-dangling': 'nothing',
        '.appdata/probe/to-helper': '/data/apps/probe/libexec/helper',
        '.appdata/probe/to-own': APP,
    }, {
        '.appdata/probe/code': 'not installed code\n', '.appdata/probe/copy': test,
        '.appdata/interp-bad/ld': linker,
        'lk/ld': linker,
        'lk/through-link': _with_linker(test, '/root/lk/ld-link'),
        'lk/through-dangling': _with_linker(test, '/root/lk/ld-dangling'),
    })


def _started(vm, command, said):
    """`command` starts a program that runs to the exit status 0 and prints `said`."""
    out = vm.out(command)
    check_in(said, out)
    check_in('run: started, exit 0', out)


def test_app_and_helper_started_through_a_link(vm):
    _plant(vm)
    _started(vm, 'linktest run /root/lk/to-app whoami', 'whoami: %s data: %s' % (APP, DATA))
    _started(vm, '%s run %s/to-helper whoami' % (APP, DATA),
             'whoami: /data/apps/probe/libexec/helper data: %s' % DATA)
    check_in('run: refused 13', vm.out('%s run /data/apps/probe/libexec/outside whoami' % APP))


def test_installed_code_is_judged_at_the_target(vm):
    check_in('map: executable', vm.out('%s map %s/to-own' % (APP, DATA)))
    check_in('map: refused 13', vm.out('%s map /data/apps/probe/code-link' % APP))


# pietest as the dynamic linker of another program: it gets that program's headers, says so and ends with 1. The
# line is its own, so the file the link leads to was mapped and ran.
RAN = 'pietest: not loaded as position independent'


def _linked(vm, program):
    out = vm.out('linktest run ' + program)
    check_in(RAN, out)
    check_in('run: started, exit 1', out)


def _not_linked(vm, program, why):
    """The program is not run, for this reason. Its start happens after spawn() has returned, so the kernel's log
    is what says why; the exit status alone would be the same for any failure."""
    out = vm.out('linktest run ' + program)
    check_in('cannot run: ' + why, out)
    check_in('%s: cannot start (error 8)' % program, out)
    check(RAN not in out, "the dynamic linker ran all the same")


def test_dynamic_linker_through_a_link(vm):
    _linked(vm, '/root/lk/through-link')
    _not_linked(vm, '/root/lk/through-dangling', 'a program names it as its dynamic linker, and it is not there')


def test_installed_apps_linker_is_judged_at_the_target(vm):
    _linked(vm, '/data/apps/interp-good/app.elf')
    _not_linked(vm, '/data/apps/interp-bad/app.elf', 'the dynamic linker of an installed app must be installed code')
