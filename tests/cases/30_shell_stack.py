"""The stack of the shell: "passwd" on the console and in the shells that "su" runs inside it.

"su" does not start a task: the new shell runs on the stack of the one it was typed in (shell/cmd_user.c)."""
import re
from c3test import *


def _say(vm, text, expect, timeout=60):
    mark = vm.mark()
    vm.send(text + '\r')
    vm.expect(expect, timeout, mark=mark, what="%r after %r" % (expect, text))
    return vm.since(mark).replace('\r', '')


def _shell_stacks(vm, prompt):
    out = _say(vm, 'ps', r'idle[\s\S]*' + prompt)
    found = [(int(m.group(1)), int(m.group(2))) for m in re.finditer(r'(\d+)/(\d+)\s+\S+\s+(?:sh|getty)\s*$', out, re.M)]
    check(found, "no shell in ps: %r" % out)
    return found


def _peak_is_safe(vm, prompt, where):
    used, size = max(_shell_stacks(vm, prompt))
    vm.note("%s: %d of %d bytes" % (where, used, size))
    check(used <= size - 2048, "%s: the shell used %d of %d bytes of stack" % (where, used, size))


def test_passwd_at_every_depth(vm):
    _say(vm, 'passwd', r'New password: ')
    _say(vm, 'root-password-1', r'Retype new password: ')
    _say(vm, 'root-password-1', r'updated successfully[\s\S]*# ')
    _peak_is_safe(vm, r'# ', "passwd on the console")
    _say(vm, 'useradd guest', r'# ')
    _say(vm, 'passwd guest', r'New password: ')
    _say(vm, 'guest-password-1', r'Retype new password: ')
    _say(vm, 'guest-password-1', r'# ')
    _say(vm, 'su guest', r'\$ ')
    _say(vm, 'passwd', r'Current password: ')
    _say(vm, 'guest-password-1', r'New password: ')
    _say(vm, 'guest-password-2', r'Retype new password: ')
    _say(vm, 'guest-password-2', r'updated successfully[\s\S]*\$ ')
    _peak_is_safe(vm, r'\$ ', "passwd after su")
    _say(vm, 'su -', r'Password: ')
    _say(vm, 'root-password-1', r'# ')
    _say(vm, 'passwd', r'New password: ')
    _say(vm, 'root-password-2', r'Retype new password: ')
    _say(vm, 'root-password-2', r'updated successfully[\s\S]*# ')
    _peak_is_safe(vm, r'# ', "passwd three shells deep")
    _say(vm, 'exit', r'\$ ')
    _say(vm, 'exit', r'# ')
    check('stack overflow' not in vm.since(0), "a stack overflow was logged")


test_passwd_at_every_depth.timeout = 300


def test_su_refuses_before_the_stack_runs_out(vm):
    depth = 0
    for _ in range(20):
        if 'too many shells' in _say(vm, 'su root', r'# '):
            break
        depth += 1
    else:
        check(False, "20 shells inside each other and su did not refuse")
    vm.note("%d shells inside the console shell" % depth)
    check(depth >= 3, "only %d levels of su" % depth)
    _peak_is_safe(vm, r'# ', "as deep as su goes")
    for _ in range(depth):
        _say(vm, 'exit', r'# ')
    check('stack overflow' not in vm.since(0), "a stack overflow was logged")


test_su_refuses_before_the_stack_runs_out.timeout = 300
