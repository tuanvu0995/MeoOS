"""Giving the GPU up (C3_drop_gpu, docs/graphics/gpu-device.md): refused to the process and to all it starts. The checks are
in the test program user/tests/nogputest.c; no GPU is needed."""
from c3test import *


def test_the_gpu_is_given_up_for_good(vm):
    if vm.sh('which nogputest')[0] != 0:
        raise Skip("needs the test programs of a TESTS=1 build")
    out = vm.sh('nogputest', 60)[1]
    check('nogputest: all passed' in out and 'FAIL' not in out, out)
