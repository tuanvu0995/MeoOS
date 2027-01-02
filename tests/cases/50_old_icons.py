"""Programs built for ABI 10 give smaller icon buffers (docs/system/app-kernel-split.md, "Old programs"): the calls they
use must never write past them. user/tests/oldicons.c makes those calls and looks behind each buffer."""
import os
import subprocess

from c3test import *
from c3test.links import plant


def test_old_calls_stay_inside_old_buffers(vm):
    build = os.path.dirname(os.path.abspath(vm.kernel))
    subprocess.run(['make', 'SOC=' + vm.arch.SOC, 'BUILD=' + build, 'pkg', 'APP=hello-pkg'], check=True,
                   stdout=subprocess.DEVNULL)
    with open(os.path.join(build, 'pkgs/hello-pkg.c3pkg'), 'rb') as f:
        package = f.read()
    vm.boot(fresh_disk=True, timeout=90)
    plant(vm, '/data/inbox', {}, files={'hello-pkg.c3pkg': package})
    vm.sign_in()
    out = vm.sh('oldicons /data/inbox/hello-pkg.c3pkg', 120)[1]
    check_eq([l for l in out.split('\n') if 'FAIL' in l], [], "the old calls")
    check_eq(out.count('ok   '), 11, "cases run")


test_old_calls_stay_inside_old_buffers.timeout = 600
