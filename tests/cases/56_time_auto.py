""""Set time automatically": the setting time.auto and the time server of /etc/ntp.conf (docs/system/time.md).

The server is tools/fake-sntp.py on this computer, which the guest reaches at 10.0.2.2: no test needs the
internet. Uses shell commands only; the switch itself is on the Date & Time page of System Settings.
"""
import os
import subprocess
import sys
from c3test import *

PORT = 20000 + os.getpid() % 20000                  # it serves this port and the five after it
MANUAL = '2026-05-20'
SERVED = '2027-03-15'


def test_the_switch_decides_whether_the_clock_follows_the_server(vm):
    vm.extra_args = list(vm.arch.NET_ARGS)
    vm.boot(fresh_disk=True, timeout=90)
    server = subprocess.Popen([sys.executable, 'tools/fake-sntp.py', '--port', str(PORT), '--time', SERVED + ' 08:30:00'])
    old = vm.out('cat /etc/ntp.conf')
    try:
        wait_for(lambda: '10.0.2.15' in vm.out('ifconfig'), 30, what="an address")
        vm.out('settings set time.auto 0')
        vm.out('echo 10.0.2.2:%d > /etc/ntp.conf' % PORT)
        vm.out('date -u -s "%s 12:00:00"' % MANUAL)
        vm.out('service start timesync')
        vm.out('sleep 5')
        check_in('2026', vm.out('date -u'), "the clock with the switch off")

        vm.out('settings set time.auto 1')          # asks the server at once
        wait_for(lambda: '2027' in vm.out('date -u'), 15, what="the time of the server")
    finally:
        vm.out("echo '%s' > /etc/ntp.conf" % old.strip().splitlines()[-1])
        vm.out('settings set time.auto 1')
        server.kill()
        server.wait()


test_the_switch_decides_whether_the_clock_follows_the_server.timeout = 150
