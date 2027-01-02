"""Essential system tasks (init, the display server, ...) cannot be ended: not by `kill`, not by a service
command, not from Task Manager, not by calling the kernel's task_kill() with any number. The protected tasks
are the kernel's own (essential_names in kernel/sched.c) and the essential services (docs/system/services.md)."""
import re
import time
from c3test import *

ALWAYS = ('idle', 'init', 'wdtd', 'tcpip', 'fsflush', 'gui', 'syslogd')  # essential tasks that always run on this machine
ESSENTIAL = ALWAYS + ('reaper',)                            # and one that only some kernels have
# permd is on the kernel's list too, but it only runs while a permission question is shown: see the permd tests
REFUSAL = 'essential system task, cannot be ended'


def _pids(vm):
    return {name: pid for pid, st, name in vm.ps() if st != 'Z' and name in ESSENTIAL}


def _all_alive(vm, before, after_what):
    now = _pids(vm)
    check_eq(now, before, "essential tasks (name: pid) after %s" % after_what)


def test_essential_tasks_are_running(vm):
    pids = _pids(vm)
    for name in ALWAYS:
        check(name in pids, "%s is not running" % name)
    check_eq(pids['idle'], 0, "pid of idle")
    check_eq(pids['init'], 1, "pid of init")


def test_kill_command_refuses_essential_tasks(vm):
    before = _pids(vm)
    for name, pid in before.items():
        for cmd in ('kill %d', 'kill -9 %d'):
            st, out = vm.sh(cmd % pid)
            check(st != 0, "%r (%s) reported success" % (cmd % pid, name))
            check_in(REFUSAL, out, "message of %r (%s)" % (cmd % pid, name))
    _all_alive(vm, before, "kill")


def test_kill_command_with_odd_arguments(vm):
    before = _pids(vm)
    for arg in ('-1', '4294967297', '4294967296', '99999999999999999999', '1x', '0x1', '01', '+1', '""', '1 1', '-9 -9 1'):
        st, out = vm.sh('kill %s' % arg)
        check(st != 0 or arg == '01', "kill %s reported success: %r" % (arg, out))
    st, out = vm.sh('kill 99999')
    check_in('No such process', out, "kill of a pid that does not exist")
    _all_alive(vm, before, "kill with odd arguments")


def test_kernel_entry_refuses_any_argument(vm):
    """task_kill() itself, through the tkill test hook: every essential pid, and numbers that could wrap or
    index outside the task table."""
    vm.need_hooks()
    before = _pids(vm)
    for pid in before.values():
        check_in('= -2 (%s)' % REFUSAL, vm.out('tkill %d' % pid), "task_kill(%d)" % pid)
    top = vm.max_tasks()                            # numbers from here on are outside the task table
    live = {p for p in vm.tasks() if p < top}       # not the idle tasks of the other cores, listed from 'top' on
    for n in (-1, -2, top, top + 1, top + 191, 65536 + top, 2147483647, -2147483648, 4294967296, 4294967297, 4294967295):
        out = vm.out('tkill %d' % n)
        m = re.search(r'task_kill\((-?\d+)\) = (-?\d+)', out)
        check(m, "tkill %d printed %r" % (n, out))
        passed, result = int(m.group(1)), int(m.group(2))
        check(passed not in live or passed in before.values(), "test setup: %d (from %d) is an ordinary live task" % (passed, n))
        if passed in before.values():
            check_eq(result, -2, "task_kill(%d) (from %d)" % (passed, n))
        else:
            check_eq(result, -1, "task_kill(%d) (from %d)" % (passed, n))
    _all_alive(vm, before, "task_kill with odd arguments")
    check_eq(vm.out('echo alive'), 'alive\n')


def test_service_command_refuses_essential_services(vm):
    before = _pids(vm)
    for op in ('stop', 'restart'):
        st, out = vm.sh('service %s gui' % op)
        check(st != 0, "service %s gui reported success" % op)
        check_in('essential system task', out, "message of service %s gui" % op)
    _all_alive(vm, before, "service stop/restart gui")
    check_in('running', re.search(r'^gui .*$', vm.out('service'), re.M).group(0), "state of the gui service")


def test_ordinary_tasks_can_still_be_ended(vm):
    """The protection must not make everything unkillable."""
    vm.sh('burn 60 &')
    pid = wait_for(lambda: {n: p for p, n in vm.tasks().items()}.get('burn'), 5, what="burn to start")
    vm.sh('kill %d' % pid, ok=True)
    wait_for(lambda: 'burn' not in vm.tasks().values(), 5, what="burn to end")
    st, out = vm.sh('service restart timesync')          # an ordinary service can be restarted
    check_eq(st, 0, "service restart timesync: %r" % out)
    wait_for(lambda: 'timesync' in vm.tasks().values(), 5, what="timesync to run again")


def test_normal_user_cannot_end_others_tasks(vm):
    before = _pids(vm)
    vm.sh('useradd eve')
    victim = {n: p for p, n in vm.tasks().items()}['settingsd']    # root's, and not essential
    m = vm.mark()
    vm.send('su eve\r')
    vm.expect(r'\$ ', 5, mark=m, what="eve's prompt")
    try:
        for pid in list(before.values()):
            st, out = vm.sh('kill %d' % pid)
            check(st != 0, "eve: kill %d reported success" % pid)
            check_in(REFUSAL, out, "eve: message of kill %d" % pid)
        st, out = vm.sh('kill %d' % victim)
        check(st != 0 and 'not permitted' in out, "eve could kill root's settingsd: %r" % out)
        vm.sh('sleep 30 &')                             # her own task: allowed
        own = wait_for(lambda: {n: p for p, n in vm.tasks().items()}.get('sleep'), 5, what="eve's sleep to start")
        vm.sh('kill %d' % own, ok=True)
    finally:
        m = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 5, mark=m, what="root's prompt after exit")
    check(victim in vm.tasks(), "settingsd is gone")
    _all_alive(vm, before, "a normal user's attempts")


def test_task_listing_shows_the_flag(vm):
    """/proc/tasks: column 8 is ESSENTIAL, the columns before it as they always were; later ones are only added."""
    lines = vm.out('cat /proc/tasks').strip().split('\n')
    header = lines[0].split()
    check_eq(header[:9], ['PID', 'PRI', 'STATE', 'STACK_USED', 'STACK_SIZE', 'RUNTIME_MS', 'NAME', 'ESSENTIAL', 'SERIAL'], "header")
    flags = {}
    for line in lines[1:]:
        f = line.split()
        check_eq(len(f), len(header), "columns of %r" % line)
        flags[f[6]] = (int(f[1]), f[7])
    for name in ESSENTIAL:
        if name in flags or name in ALWAYS:
            check_eq(flags[name][1], '1', "ESSENTIAL column of %s" % name)
    for name in ('timesync', 'settingsd'):        # (the console's shell is an essential service now)
        check_eq(flags[name][1], '0', "ESSENTIAL column of %s" % name)
    for name, (prio, flag) in flags.items():
        if prio == 0:
            check_eq(flag, '1', "an idle task (priority 0) must be essential: %s" % name)


def _permd_rows(vm):
    return [l.split() for l in vm.out('cat /proc/tasks').strip().split('\n')[1:] if l.split()[6] == 'permd']


def test_app_with_a_protected_name_is_not_protected(vm):
    """The flag comes from who created the task, not from its name alone: a permd
    started by hand from the shell is an ordinary task. (With no question to show it ends by itself.)"""
    protected_before = [r[0] for r in _permd_rows(vm) if r[7] == '1']
    vm.sh('permd &')
    time.sleep(0.3)
    for r in _permd_rows(vm):
        if r[0] in protected_before:
            continue
        check_eq(r[7], '0', "ESSENTIAL column of a permd started from the shell (pid %s)" % r[0])
        vm.sh('kill %s' % r[0])
    wait_for(lambda: [r[0] for r in _permd_rows(vm) if r[7] == '1'] == protected_before, 5,
             what="only the permd tasks from before to be left")


def _su(vm, user):
    m = vm.mark()
    vm.send('su %s\r' % user)
    vm.expect(r'\$ ', 5, mark=m, what="%s's prompt" % user)


def _exit_su(vm):
    m = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 5, mark=m, what="root's prompt after exit")


def test_permd_started_on_demand_is_protected(vm):
    """permd shows the question when a sandboxed app asks for a permission the user has not
    decided yet. The sandbox starts it on demand and it ends about 3 s after the last question.

    What is expected (decided by the owner of the sandbox, fix on branch sandbox-next): permd runs as root, so
    an ordinary user cannot end it; root can (a hung permd must not block every later question until a
    restart), so it is NOT an essential task and its ESSENTIAL column is 0. If root ends it in the middle of a
    question, the request ends as denied or is asked again; it is never allowed.

    Needs an image with the Sandbox Demo app (make ... SANDBOX_DEMO=1); skipped otherwise."""
    vm.need_hooks()
    st, out = vm.sh('sandbox install sandboxdemo demo Sandbox Demo')
    if st != 0:
        raise Skip("this image has no Sandbox Demo app (build with SANDBOX_DEMO=1): %s" % out.strip()[:80])
    if vm.sh('id eve')[0] != 0:
        vm.sh('useradd eve')
    # Only an app with a window may put a question on the screen: ask from the window of the demo
    # as the user whose desktop it is: a program of another user cannot put a question on their screen
    if vm.desktop_user != 'root':
        _su(vm, vm.desktop_user)
    vm.sh('demo &')
    if vm.desktop_user != 'root':
        _exit_su(vm)
    w = wait_for(lambda: vm.window('Sandbox Demo'), 10, what="the window of the demo")
    vm.click_text('Documents', w)
    try:
        wait_for(lambda: re.search(r'\bpermd\b', vm.out('cat /proc/procs')), 15, step=0.3,
                 what="permd to be started for the question (a line in /proc/procs)")
        rows = _permd_rows(vm)
        check(rows, "permd is in /proc/procs but no task is called permd")
        for r in rows:
            check_eq(r[7], '0', "ESSENTIAL column of permd (pid %s): root must be able to end a hung permd" % r[0])
        _su(vm, 'eve')
        try:
            for r in rows:
                st, out = vm.sh('kill %s' % r[0])
                check(st != 0 and 'not permitted' in out, "an ordinary user could end permd (pid %s): %r" % (r[0], out))
        finally:
            _exit_su(vm)
        check_eq(sorted(x[0] for x in _permd_rows(vm)), sorted(x[0] for x in rows), "permd tasks after the user's attempts")
        time.sleep(0.6)                                  # the window ignores clicks for its first half second
        for r in rows:
            vm.sh('kill %s' % r[0], ok=True)             # root may
        # the request must not come out as allowed: refused, or the question is shown again by a new permd
        def outcome():
            new = [x[0] for x in _permd_rows(vm) if x[0] not in [r[0] for r in rows]]
            if new:
                return 'asked again'
            return 'denied' if vm.find_text('List Documents', w, exact=False) else None
        got = wait_for(outcome, 20, step=0.5, what="the request to end as denied or to be asked again after permd was ended")
        listed = [l for l in vm.out('sandbox list').split('\n') if l.startswith('demo ')]
        check(listed and 'documents=ask' in listed[0],
              "the question was never answered (permd was ended), but the answer is recorded as: %r" % listed)
        vm.note("after root ended permd in the middle of a question: %s" % got)
    finally:
        for p, n in vm.tasks().items():                  # do not wait 110 s for the question to time out
            if n in ('demo', 'sandboxdemo', 'permd'):
                vm.sh('kill %d' % p)


test_permd_started_on_demand_is_protected.timeout = 120


def test_setter_marks_and_unmarks_a_task(vm):
    vm.need_hooks()
    vm.sh('sleep 120 &')
    pid = wait_for(lambda: {n: p for p, n in vm.tasks().items()}.get('sleep'), 5, what="sleep to start")
    check_in('= 0', vm.out('tessential %d 1' % pid), "root sets the flag")
    st, out = vm.sh('kill %d' % pid)
    check(st != 0 and REFUSAL in out, "a task marked essential was killed: %r" % out)
    check(pid in vm.tasks(), "the marked task is gone")
    check_in('= 0', vm.out('tessential %d 0' % pid), "root clears the flag")
    vm.sh('kill %d' % pid, ok=True)
    wait_for(lambda: vm.ended(pid), 5, what="the unmarked task to end")
    top = vm.max_tasks()
    out = vm.out('cat /proc/tasks; tessential %d 1' % (top - 1))     # one command: nothing can take the slot in between
    used = set(int(l.split()[0]) for l in out.split('\n')[1:] if l.split() and l.split()[0].isdigit())
    if top - 1 not in used:
        check_in('= -1', out, "setter on a free task slot (%d)" % (top - 1))
    check_in('= -1', vm.out('tessential %d 1' % top), "setter on the first number outside the table")
    check_in('= -1', vm.out('tessential %d 1' % (top + 35)), "setter on a number outside the table")
    check_in('= -2', vm.out('tessential 0 0'), "the idle task cannot be unprotected")


def test_setter_is_for_root_only(vm):
    vm.need_hooks()
    before = _pids(vm)
    if vm.sh('id eve')[0] != 0:
        vm.sh('useradd eve')
    m = vm.mark()
    vm.send('su eve\r')
    vm.expect(r'\$ ', 5, mark=m, what="eve's prompt")
    try:
        check_in('= -3', vm.out('tessential %d 0' % before['gui']), "eve clears the flag of gui")
        check_in('= -3', vm.out('tessential %d 0' % before['init']), "eve clears the flag of init")
        vm.sh('sleep 30 &')
        own = wait_for(lambda: {n: p for p, n in vm.tasks().items()}.get('sleep'), 5, what="eve's sleep to start")
        check_in('= -3', vm.out('tessential %d 1' % own), "eve protects her own task")
        vm.sh('kill %d' % own, ok=True)
        st, out = vm.sh('kill %d' % before['gui'])
        check(st != 0, "eve killed gui")
    finally:
        m = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 5, mark=m, what="root's prompt after exit")
    _all_alive(vm, before, "a normal user's attempts on the setter")


def _row(vm, w, name):
    """The row of a task in Task Manager's table, scrolling down to it if the table is longer than its box."""
    head = vm.wait_text('Name', w, exact=False)      # the sorted column carries an arrow
    for _ in range(8):
        t = vm.find_text(name, w, exact=True)           # exact: "idle" must not match "idle1"
        if t:
            return t
        vm.scroll(head.x + 40, head.y + 120, -3)
        time.sleep(0.3)
    return None


def test_task_manager_cannot_end_essential_tasks(vm):
    """Task Manager does not offer End task for a system task (its button stays disabled); if it did, the
    kernel would still refuse, which test_kernel_entry_refuses_any_argument checks."""
    vm.need_hooks()
    before = _pids(vm)
    w = vm.launch('taskmgr', 'Task Manager')
    try:
        vm.key('a')                                     # also the tasks that are asleep, which most system tasks are
        vm.click_text('Name', w)                     # sort by name: the rows stop moving every second
        for name in ('init', 'gui', 'idle'):
            row = _row(vm, w, name)
            if row is None:                             # not listed at all: nothing is offered for it
                check(name == 'idle', "Task Manager's table has no row %r (filter All)" % name)
                vm.note("Task Manager does not list %s" % name)
                continue
            vm.click(*row.center)
            vm.click_text('End task', w)
            try:
                vm.wait_text('End task?', w, timeout=1.5)
                asked = True
            except TestFailure:
                asked = False
            if asked:                                   # go on: does the kernel stop it?
                vm.click_text('End task', w, nth=-1)
            _all_alive(vm, before, "End task on %s in Task Manager" % name)
            check(not asked, "Task Manager offers to end %s (the kernel refused)" % name)
    finally:
        vm.sh('kill %d' % w.pid)
        vm.wait_no_window(pid=w.pid)


test_task_manager_cannot_end_essential_tasks.timeout = 90


def test_system_still_works_afterwards(vm):
    check_eq(vm.out('echo ok > /root/protect.txt; cat /root/protect.txt'), 'ok\n', "file access")
    vm.need_hooks()
    w = vm.launch('counter', 'Counter')
    vm.click_text('+', w)
    check(vm.wait_text('1', w), "the display server no longer handles clicks")
    vm.close_window(w)
