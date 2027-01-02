"""Background tasks of installed apps (docs/packages/packages.md, "Background tasks"; docs/system/services.md).

The sample rust/pkg-samples/task-pkg is built on this computer, packed in two versions and put into the folder
/data/inbox of the machine's disk (the amd64 system has no program that downloads yet). Its task is a program that says that it runs and then sleeps. The first version has
two tasks, "sync" (at sign-in, the app's own program) and "tick" (every 60 s, another file of the package); the
update has "sync" alone, from that other file."""
import os
import re
import subprocess
import sys
import time

from c3test import *
from c3test.links import plant
from c3test.vm import load_arch

BOOT = False                    # the setup boots the machine itself, after building the packages

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SYNC, TICK = 'task-pkg.sync', 'task-pkg.tick'
CONF = 'id = %s\nname = Task Package\nversion = %s\npermissions = background\n'
USER = 'tester'                 # the account Vm.sign_in() makes


def _run(*args):
    r = subprocess.run(args, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    check(r.returncode == 0, "%s failed:\n%s" % (' '.join(args), r.stdout[-3000:]))


def _pack(build, work, name, ident, version, tasks):
    """A package of the sample's program under `ident`, with a copy of it as bin/other."""
    elf = os.path.join(build, 'pkgs/target', load_arch().RUST_TARGET, 'release/task-pkg')
    files = os.path.join(work, 'files', 'bin')
    os.makedirs(files, exist_ok=True)
    with open(elf, 'rb') as f, open(os.path.join(files, 'other'), 'wb') as g:
        g.write(f.read())
    conf = os.path.join(work, name + '.conf')
    with open(conf, 'w') as f:
        f.write(CONF % (ident, version))
        for task, exe, start in tasks:
            f.write('task.%s.exec = %s\ntask.%s.start = %s\n' % (task, exe, task, start))
    out = os.path.join(work, name + '.c3pkg')
    _run(sys.executable, 'sdk/tools/c3pkg.py', 'build', '--key', os.path.join(build, 'keys/pkg-test.key'),
         '--conf', conf, '--elf', elf, '--files', os.path.dirname(files),
         '--arch', load_arch().RUST_TARGET.split('-')[0],         # the tool's default is aarch64, not the system's
         '-o', out)
    return out


def _services(vm):
    """/proc/services as {name: fields}."""
    lines = vm.out('cat /proc/services').split('\n')
    head = lines[0].split()
    return {f[0]: dict(zip(head, f)) for f in (l.split() for l in lines[1:]) if len(f) == len(head)}


def _state(vm, name):
    return _services(vm).get(name, {}).get('STATE')


def _wait_state(vm, name, state, timeout=10.0):
    wait_for(lambda: _state(vm, name) == state, timeout, step=0.3, what="%s to be %s" % (name, state))
    return _services(vm)[name]


def _procs(vm):
    return [l for l in vm.out('cat /proc/procs').split('\n') if 'task-pkg' in l]


def _log(vm, name):
    return vm.sh('service log %s' % name)[1]


def _sign_in(vm):
    """Sign in again. A log out that is still closing the session refuses for a moment."""
    wait_for(lambda: vm.sh('session login %s -n' % USER)[0] == 0, 15, step=0.3, what="the sign-in")


def _install(vm, name, ok=True):
    return vm.sh('pkg install /data/inbox/%s.c3pkg' % name, 40, ok=ok)[1]


def test_setup(vm):
    build = os.path.dirname(os.path.abspath(vm.kernel))
    work = os.path.join(vm.outdir, 'app-tasks')
    os.makedirs(work, exist_ok=True)
    _run('make', 'SOC=' + vm.arch.SOC, 'BUILD=' + build, 'pkg', 'APP=task-pkg')
    two = [('sync', 'app.elf', 'login'), ('tick', 'bin/other', 'timer:60')]
    _pack(build, work, 'v1', 'task-pkg', '1.0.0', two)
    _pack(build, work, 'v2', 'task-pkg', '1.1.0', [('sync', 'bin/other', 'login')])
    _pack(build, work, 'more', 'task-more', '1.0.0', two)
    # a task whose program is also called app.elf, and declares a permission the app's does not (hello-pkg)
    _run('make', 'SOC=' + vm.arch.SOC, 'BUILD=' + build, 'pkg', 'APP=hello-pkg')
    nested = os.path.join(work, 'nested')
    os.makedirs(os.path.join(nested, 'files', 'bin'), exist_ok=True)
    with open(os.path.join(build, 'pkgs/target', load_arch().RUST_TARGET, 'release/hello-pkg'), 'rb') as f, \
            open(os.path.join(nested, 'files', 'bin', 'app.elf'), 'wb') as g:
        g.write(f.read())
    os.replace(_pack(build, nested, 'nested', 'task-pkg', '1.0.0', [('sync', 'bin/app.elf', 'login')]),
               os.path.join(work, 'nested.c3pkg'))
    packages = {}
    for name in ('v1', 'v2', 'more', 'nested'):
        with open(os.path.join(work, name + '.c3pkg'), 'rb') as f:
            packages[name + '.c3pkg'] = f.read()
    vm.boot(fresh_disk=True, timeout=90)
    plant(vm, '/data/inbox', {}, files=packages)
    vm.sign_in()                    # on a busy computer the login screen may come up after the console login
    check_eq(vm.desktop_user, USER, "the account signed in at the screen")


test_setup.timeout = 600


def test_not_allowed_before_the_grant(vm):
    _install(vm, 'v1')
    s = _wait_state(vm, SYNC, 'not-allowed')
    check_eq((s['START'], s['OWNER'], s['PID'], s['BOOT']), ('login', 'task-pkg', '-', 'on'), "the line of the task")
    check_eq(_state(vm, TICK), 'not-allowed', "the timer task")
    check_in('not allowed', vm.out('service'), "the list")
    vm.sh('service start %s' % SYNC, ok=False)
    check_eq(_procs(vm), [], "processes of the app")


def test_runs_when_allowed_with_the_fixed_limits(vm):
    vm.out('sandbox allow task-pkg background %s' % USER)
    s = _wait_state(vm, SYNC, 'running')
    wait_for(lambda: 'window: ' in _log(vm, SYNC), 10, step=0.5, what="the task's output")
    log = _log(vm, SYNC)
    uid = vm.out('cat /etc/passwd').split('\n%s:' % USER)[1].split(':')[1]
    check_in('task running as uid %s' % uid, log, "who it runs as")
    check_in('window: refused', log, "a task has no window")
    pid = s['PID']
    proc = [l.split() for l in _procs(vm) if l.split()[0] == pid]
    check(proc and 'sync' in proc[0] and 'task-pkg' in proc[0], "the process of the task: %r" % _procs(vm))
    task = [l for l in vm.out('cat /proc/tasks').split('\n') if l.split()[:1] == [pid]]
    vm.note('task line: %s; process line: %s' % (task[0].strip() if task else '?', ' '.join(proc[0])))
    check_eq(_state(vm, TICK), 'waiting', "the timer task waits for its first time")


def test_the_timer_task_runs_after_its_period(vm):
    _wait_state(vm, TICK, 'running', 90)
    check_in('window: refused', _log(vm, TICK), "a program other than app.elf is the same app")


test_the_timer_task_runs_after_its_period.timeout = 150


def test_survives_a_lock(vm):
    before = _services(vm)
    vm.out('session lock')
    time.sleep(2)
    after = _services(vm)
    for name in (SYNC, TICK):
        check_eq((after[name]['STATE'], after[name]['PID']), ('running', before[name]['PID']), name)
    vm.out('session logout')


def test_gone_at_log_out_and_back_at_sign_in(vm):
    wait_for(lambda: vm.out('session').startswith('none'), 10, what="the log out")
    check_eq(_procs(vm), [], "processes of the app after the log out")
    s = _services(vm)
    check_eq((s[SYNC]['STATE'], s[SYNC]['PID'], s[TICK]['STATE']), ('off', '-', 'off'), "their lines")
    vm.sh('service start %s' % SYNC, ok=False)
    _sign_in(vm)
    _wait_state(vm, SYNC, 'running')
    # the log out itself, measured: the tasks must be gone within 2 s of it
    pid = _services(vm)[SYNC]['PID']
    t0 = time.time()
    vm.out('session logout')
    wait_for(lambda: not any(l.split()[0] == pid for l in _procs(vm)), 5, step=0.1, what="the task to end")
    took = time.time() - t0
    vm.note('gone %.2f s after "session logout"' % took)
    check(took < 2.0 * float(os.environ.get('C3_TIMEOUT_SCALE', 1)), "the task was still there after %.1f s" % took)
    _sign_in(vm)
    _wait_state(vm, SYNC, 'running')


def test_no_room_in_the_service_table(vm):
    used = len(_services(vm))
    fill = 32 - used - 1                                    # leave one entry: task-more has two tasks
    vm.out('mkdir -p /etc/services.d')
    for i in range(fill):
        vm.out('echo exec=sh > /etc/services.d/fill%d.svc' % i)
    vm.out('service reload')
    check_eq(len(_services(vm)), 31, "the table")
    out = _install(vm, 'more', ok=False)
    check_in('too many background tasks', out, "the refusal")
    check('task-more' not in vm.out('pkg list'), "the refused app is installed")
    vm.out('rm /etc/services.d/fill*.svc; service reload')
    check_eq(len(_services(vm)), used, "the table afterwards")


test_no_room_in_the_service_table.timeout = 120


def test_a_revoked_permission_stops_the_tasks(vm):
    vm.out('sandbox deny task-pkg background %s' % USER)
    _wait_state(vm, SYNC, 'not-allowed')
    check_eq(_procs(vm), [], "processes after the permission was taken")
    vm.out('sandbox allow task-pkg background %s' % USER)
    _wait_state(vm, SYNC, 'running')


def test_who_may_control_a_task(vm):
    m = vm.mark()
    vm.send('su - %s\r' % USER)
    vm.expect(r'\$ ', 10, mark=m, what="the user's prompt")
    try:
        vm.sh('service stop %s' % SYNC, ok=True)
        vm.sh('service start %s' % SYNC, ok=True)
        for refused in ('service', 'service stop sshd', 'service disable gui', 'service reload', 'service restart %s' % SYNC,
                        'service status %s' % SYNC):
            vm.sh(refused, ok=False)
    finally:
        m = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 10, mark=m, what="root's prompt")
    _wait_state(vm, SYNC, 'running')


def test_the_switch_in_settings_stays_off(vm):
    w = vm.launch('prefs services', 'System Settings')
    row = vm.wait_text('Task Package: sync', w, timeout=15)
    head = vm.wait_text('Run', w)
    shot = vm.screendump()
    shot.save_png(os.path.join(vm.outdir, 'services-page.png'))
    vm.click(*row.center)                                   # choosing the row must not use its switch
    time.sleep(1.0)
    check_eq(_services(vm)[SYNC]['BOOT'], 'on', "after a click on the task's name")
    vm.click(head.center[0], row.center[1])                 # the switch is below the "Run" heading
    wait_for(lambda: _services(vm)[SYNC]['BOOT'] == 'off', 8, step=0.3, what="the switch to be saved")
    _wait_state(vm, SYNC, 'disabled')
    check_eq([l for l in _procs(vm) if ' sync ' in l], [], "the process after the switch")
    check_in(SYNC, vm.out('cat /etc/services.off'), "the state file")
    vm.close_window(w)
    vm.reboot(timeout=60)
    vm.sign_in()
    check_eq(_state(vm, SYNC), 'disabled', "after a restart and a sign-in")
    check_eq(_state(vm, TICK), 'waiting', "the other task is on as before")
    w = vm.launch('prefs services', 'System Settings')
    row = vm.wait_text('Task Package: sync', w, timeout=15)
    vm.click(vm.wait_text('Run', w).center[0], row.center[1])
    _wait_state(vm, SYNC, 'running')
    vm.close_window(w)


test_the_switch_in_settings_stays_off.timeout = 180


def test_a_program_started_by_hand_is_not_the_app(vm):
    """The task's program has the app's rights only when the service manager starts it."""
    before = {l.split()[0] for l in vm.out('cat /proc/procs').split('\n')[1:] if l}
    vm.sh('/data/apps/task-pkg/bin/other &')
    def started():
        return [l for l in vm.out('cat /proc/procs').split('\n')[1:] if l and l.split()[0] not in before]
    line = wait_for(started, 8, step=0.3, what="the program started by hand")[0]
    check_in('file-', line, "its identity")
    check('task-pkg' not in line.split(), "it runs as the app: %r" % line)
    vm.sh('kill %s' % line.split()[0])


def _switch_to(vm, user):
    """Sign the current user out and `user` in."""
    vm.sh('session logout')
    wait_for(lambda: vm.sh('session login %s -n' % user)[0] == 0, 15, step=0.3, what="the sign-in of %s" % user)


def test_the_switch_is_per_user(vm):
    other = 'second'
    vm.out('useradd %s' % other)
    vm.out('sandbox allow task-pkg background %s' % other)
    vm.out('service disable %s' % SYNC)                     # for the signed-in user
    vm.out('service stop %s' % SYNC)
    _switch_to(vm, other)
    check_eq(_wait_state(vm, SYNC, 'running')['BOOT'], 'on', "the other user's switch")
    vm.out('service disable %s' % SYNC)
    _switch_to(vm, USER)
    check_eq(_wait_state(vm, SYNC, 'disabled')['BOOT'], 'off', "the first user's switch is kept")
    lines = vm.out('cat /etc/services.off').split()
    check_eq(len([l for l in lines if l.startswith(SYNC + ':')]), 2, "a line per user in %r" % lines)
    vm.out('userdel %s' % other)
    wait_for(lambda: len(vm.out('cat /etc/services.off').split()) == len(lines) - 1, 8, step=0.3,
             what="the removed account's switch to be dropped")
    vm.out('service enable %s' % SYNC)
    vm.out('service start %s' % SYNC)
    _wait_state(vm, SYNC, 'running')


test_the_switch_is_per_user.timeout = 120


def test_a_switch_that_does_not_fit_is_refused(vm):
    """The state file is read up to 4095 bytes, so a longer one is never written: the switch would be lost."""
    vm.out('cp /etc/services.off /tmp/services.off')
    size = len(vm.sh('cat /etc/services.off')[1])
    while size < 4060:
        line = 'fill-' + 'x' * min(90, 4085 - size)
        vm.out('echo %s >> /etc/services.off' % line)
        size += len(line) + 1
    full = vm.out('cat /etc/services.off')
    try:
        check_in('services.off', vm.sh('service disable %s' % SYNC, ok=False)[1], "the refusal")
        check_eq(_services(vm)[SYNC]['BOOT'], 'on', "the switch")
        check_eq(vm.out('cat /etc/services.off'), full, "the state file")
    finally:
        vm.out('cp /tmp/services.off /etc/services.off')


test_a_switch_that_does_not_fit_is_refused.timeout = 180


def test_a_switch_that_cannot_be_written_changes_nothing(vm):
    """The new state file is written beside the old one: if that fails, the old one stays."""
    # only the switch lines: a message of the kernel log may land in the console in the middle of an answer
    switches = lambda: [l for l in vm.sh('cat /etc/services.off')[1].split() if l.startswith(('task-pkg.', 'fill-'))]
    before = switches()
    vm.out('mkdir /etc/services.off.new')
    try:
        check_in('services.off', vm.sh('service disable %s' % SYNC, ok=False)[1], "the refusal")
        check_eq(_services(vm)[SYNC]['BOOT'], 'on', "the switch")
        check_eq(switches(), before, "the state file")
    finally:
        vm.out('rmdir /etc/services.off.new')


def test_an_update_stops_the_tasks_first(vm):
    _wait_state(vm, SYNC, 'running')
    before = [l.split()[1] for l in _procs(vm)]             # the serial numbers of the app's processes
    _install(vm, 'v2')
    _wait_state(vm, SYNC, 'running')
    after = [l.split()[1] for l in _procs(vm)]
    check(len(after) == 1 and after[0] not in before, "processes before %r and after %r" % (before, after))
    check_in('/data/apps/task-pkg/bin/other', vm.out('service status %s' % SYNC), "the new version's program")
    check(TICK not in _services(vm), "a task the new version does not have is still listed")


test_an_update_stops_the_tasks_first.timeout = 120


def test_removal_leaves_nothing(vm):
    vm.out('service disable %s' % SYNC)
    vm.out('pkg remove task-pkg', 40)
    check(not [n for n in _services(vm) if n.startswith('task-pkg.')], "lines of the removed app")
    check('task-pkg' not in vm.sh('cat /etc/services.off')[1], "its switch is still in the state file")
    check_eq(_procs(vm), [], "its processes")


def test_a_second_app_elf_grants_nothing(vm):
    """What the app may ask for is what <id>/app.elf declares, not a task's program that is also named app.elf."""
    _install(vm, 'nested')
    vm.out('sandbox allow task-pkg background %s' % USER)
    wait_for(lambda: _state(vm, SYNC) == 'running' or _services(vm).get(SYNC, {}).get('LAST_END', '-') != '-', 10,
             step=0.3, what="the task to have started")
    check_in('does not ask for', vm.sh('sandbox allow task-pkg net-listen %s' % USER, ok=False)[1],
             "a permission only the task's program declares")
    vm.out('pkg remove task-pkg', 40)


test_a_second_app_elf_grants_nothing.timeout = 120
