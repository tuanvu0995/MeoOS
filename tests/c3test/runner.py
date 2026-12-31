"""Test runner: finds tests/cases/*.py, runs each test with a timeout, prints ok/FAIL lines, keeps logs on failure.

A case file is a Python module. Functions named test_* run in the order they are written and get the VM as
their argument. One VM (with a fresh, empty disk) is booted per file and shared by its tests, so a test may
build on the one before it; a file-level BOOT = False means the file starts QEMU itself.

Because of that, choosing a test by name also runs every test written before it in its file: they prepare the
files and settings it may look for, and without them it could fail as if the system had lost data.

    from c3test import *

    def test_echo(vm):
        check_eq(vm.out('echo hi'), 'hi\\n')

    test_echo.timeout = 20        # seconds (default 60)
    test_echo.known_bug = "SHELL-1"   # a bug listed in tests/BUGS.md: a failure is reported as "known" and does
                                      # not fail the run; when the test passes again the run says so
"""
import importlib.util
import os
import shutil
import sys
import threading
import time
import traceback

from .vm import Vm, TestFailure, Skip

DEFAULT_TIMEOUT = 60


def load_cases(case_dir, filters):
    """The tests to run, per file: (group, module, [(name, function)], names added to prepare the chosen ones)."""
    cases = []
    for fn in sorted(os.listdir(case_dir)):
        if not fn.endswith('.py') or fn[0] in '_.':
            continue
        spec = importlib.util.spec_from_file_location('case_' + fn[:-3], os.path.join(case_dir, fn))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        tests = [(n, f) for n, f in vars(mod).items() if n.startswith('test_') and callable(f)]
        tests.sort(key=lambda t: t[1].__code__.co_firstlineno)
        group = fn[:-3]
        chosen = [i for i, (n, _) in enumerate(tests)
                  if not filters or any(x in group + '.' + n for x in filters)]
        if not chosen:
            continue
        sel = tests[:chosen[-1] + 1]
        added = {n for i, (n, _) in enumerate(sel) if i not in chosen}
        cases.append((group, mod, sel, added))
    return cases


def run_one(fn, vm, timeout):
    """Run fn(vm) in a thread. Returns None (passed) or a failure message."""
    result = {}

    def body():
        try:
            fn(vm)
        except Skip as e:
            result['skip'] = str(e)
        except TestFailure as e:
            result['err'] = str(e)
        except Exception:
            result['err'] = traceback.format_exc()
    t = threading.Thread(target=body, daemon=True)
    t.start()
    t.join(timeout)
    if t.is_alive():
        result['err'] = "TIMEOUT after %d s" % timeout
        result['timeout'] = True
        result['err'] += hang_text(vm)
        vm.stop()                       # unblocks the test thread: its next console/QMP call fails
        t.join(10)
    return result.get('err'), result.get('timeout', False), result.get('skip')


def hang_text(vm):
    """Where the CPU is, when the system no longer answers (empty text when it cannot be found out)."""
    try:
        return "\n\n" + vm.hang_report() if vm.alive() else ""
    except Exception:
        return ""


def healthy(vm):
    try:
        return vm.alive() and vm.sh('true', timeout=5)[0] == 0
    except Exception:
        return False


LOG_TAIL = 64 * 1024        # bytes kept of each log of a failed test file


def trim(gdir, failed):
    """Keep no more of a test file's output than is useful, to spare the disk: nothing when it passed; when it
    failed, the failure texts, one screenshot and the end of each log. C3_KEEP=1 keeps everything."""
    if not failed:
        shutil.rmtree(gdir, ignore_errors=True)
        return
    shot = False
    for name in sorted(os.listdir(gdir)) if os.path.isdir(gdir) else []:
        path = os.path.join(gdir, name)
        if name.endswith('.fail.txt'):
            continue
        if name.endswith('.fail.png') and not shot:
            shot = True
        elif name.endswith('.log'):
            with open(path, 'rb+') as f:
                if f.seek(0, os.SEEK_END) > LOG_TAIL:
                    f.seek(-LOG_TAIL, os.SEEK_END)
                    tail = f.read()
                    f.seek(0)
                    f.write(tail)
                    f.truncate()
        elif os.path.isdir(path):
            shutil.rmtree(path, ignore_errors=True)
        else:
            os.unlink(path)


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    listing = '-l' in argv
    filters = [a for a in argv if not a.startswith('-')]
    out = os.environ.get('C3_OUT') or os.path.join(root, 'out', time.strftime('%Y%m%d-%H%M%S') + '-%d' % os.getpid())
    scale = float(os.environ.get('C3_TIMEOUT_SCALE', '1'))
    cases = load_cases(os.path.join(root, 'cases'), filters)
    if listing:
        for group, _, tests, added in cases:
            for n, _ in tests:
                print("%s.%s%s" % (group, n, "  (added: prepares a chosen test)" if n in added else ""))
        return 0
    if not cases:
        print("no test matches %s" % filters)
        return 2
    os.makedirs(out, exist_ok=True)
    passed, failed, known, skipped = 0, [], [], []
    t_all = time.time()
    for group, mod, tests, added in cases:
        if added:
            print("note  %s: also running %d earlier test(s) that prepare the chosen ones" % (group, len(added)),
                  flush=True)
        gdir = os.path.join(out, group)
        vm = Vm(gdir, name=group)
        boot = getattr(mod, 'BOOT', True)
        boot_err = None
        if boot:
            try:
                vm.boot(fresh_disk=True)
            except Exception as e:
                boot_err = "boot failed: %s" % e
        for name, fn in tests:
            full = "%s.%s" % (group, name)
            t0 = time.time()
            if boot_err:
                err, timed_out, skip = boot_err, False, None
            else:
                vm.notes = []
                err, timed_out, skip = run_one(fn, vm, getattr(fn, 'timeout', DEFAULT_TIMEOUT) * scale)
            dt = time.time() - t0
            notes = "".join("\n        " + n for n in vm.notes)
            bug = getattr(fn, 'known_bug', None)
            if skip:
                skipped.append((full, skip))
                print("skip  %-52s %5.1fs  %s" % (full, dt, skip), flush=True)
                continue
            if err is None:
                passed += 1
                print("ok    %-52s %5.1fs%s" % (full, dt, "  FIXED: remove known_bug %s and its entry in tests/BUGS.md" % bug if bug else "") + notes, flush=True)
                continue
            if bug and not timed_out:
                known.append(full)
                # the message is shown so that a failure for another reason is not taken for the known bug
                print("known %-52s %5.1fs  %s (tests/BUGS.md): %s" % (full, dt, bug, err.strip().split('\n')[0]), flush=True)
                if not healthy(vm):
                    try:
                        vm.stop()
                        vm.boot()
                    except Exception as e:
                        boot_err = "the system did not come back after %s: %s" % (full, e)
                continue
            failed.append(full)
            if not timed_out and not healthy(vm):
                err += "\n\nthe system no longer answers on the console" + hang_text(vm)
            first = err.strip().split('\n')[0]
            print("FAIL  %-52s %5.1fs  %s" % (full, dt, first) + notes, flush=True)
            with open(os.path.join(gdir, name + '.fail.txt'), 'w') as f:
                f.write(err + "\n\n--- last console output ---\n" + vm.since(max(0, vm.total - 4000)))
            try:
                if vm.alive():
                    vm.screendump(name + '.fail')
            except Exception:
                pass
            # leave the next test a working system: no stray windows, and a new boot (same disk) if it is stuck
            try:
                if healthy(vm):
                    vm.close_all_windows()
            except Exception:
                pass
            if boot and not boot_err and not healthy(vm):
                try:
                    vm.stop()
                    vm.boot()
                except Exception as e:
                    boot_err = "the system did not come back after %s: %s" % (full, e)
        vm.cleanup()
        if os.environ.get('C3_KEEP') != '1':
            trim(gdir, any(f.startswith(group + '.') for f in failed))
    total = passed + len(failed) + len(known) + len(skipped)
    print("\n%d tests, %d passed, %d failed, %d known bugs, %d skipped, %.0f s" %
          (total, passed, len(failed), len(known), len(skipped), time.time() - t_all))
    for full, why in skipped:
        print("skipped: %s: %s" % (full, why))
    if failed:
        print("failed: " + " ".join(failed))
        print("failure texts, a screenshot and the end of the logs: %s" % out)
        return 1
    if os.environ.get('C3_KEEP') != '1':
        shutil.rmtree(out, ignore_errors=True)
    return 0
