"""Network: tasks killed in the middle of network calls must not take the network stack down.

Status: runs; test_kill_during_network_calls fails today (NET-1 in tests/BUGS.md): a task killed inside a
network call leaves the stack locked (net/sys_arch.c).

The machine gets a network card on QEMU's user network; a small web server of the test listens on this
computer (127.0.0.1, a free port chosen by the system), which the guest reaches as 10.0.2.2. No fixed host port.

  C3_NET_KILL_ROUNDS=40     how many busy network tasks are started and killed
"""
import http.server
import os
import re
import threading
import time
from c3test import *

BOOT = False            # needs a machine with a network card


class _Quiet(http.server.BaseHTTPRequestHandler):
    def do_HEAD(self):
        self.send_response(200)
        self.send_header('X-Test', 'head')
        self.end_headers()

    def do_POST(self):
        sent = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        body = b'%s %s [%s]\n' % (self.command.encode(), (self.headers.get('X-Kind') or '-').encode(), sent)
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path in ('/moved', '/missing'):
            self.send_response(302 if self.path == '/moved' else 404)
            if self.path == '/moved':
                self.send_header('Location', '/')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        body = b'c3os-net-test ' + b'x' * 2000 + b'\n'
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


def _server():
    srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), _Quiet)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def _settled(vm):
    last = None
    for _ in range(20):
        cur = vm.heap()
        if cur == last:
            return cur
        last = cur
        time.sleep(0.3)
    return last


def test_network_is_up(vm):
    vm.extra_args = list(vm.arch.NET_ARGS)
    vm.boot(fresh_disk=True, timeout=90)
    vm.srv = _server()
    vm.url = 'http://%s:%d/' % (vm.arch.HOST_ADDR, vm.srv.server_address[1])
    wait_for(lambda: re.search(r'inet (addr:)?10\.0\.2\.\d+', vm.out('ifconfig')), 30, step=1, what="an address from DHCP")
    check_in('c3os-net-test', vm.out('wget %s -O -' % vm.url, timeout=30), "a page fetched from the test's web server")


test_network_is_up.timeout = 150


def test_a_save_keeps_working_on_a_file_of_a_foreign_group(vm):
    vm.out('useradd bob')
    vm.out('echo old > /tmp/g; chown bob:root /tmp/g; chmod 664 /tmp/g')
    mark = vm.mark()
    vm.send('su - bob\r')
    vm.expect(r'\$ ', 10, mark=mark, what="bob's prompt")
    saved = vm.sh('curl -s -o /tmp/g %s' % vm.url, timeout=30)
    mark = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=mark, what="root's prompt")
    check_eq(saved[0], 0, saved[1])
    check_in('c3os-net-test', vm.out('cat /tmp/g'))
    # the group could not be kept: bob's own, with no more than the others had
    line = vm.out('ls -l /tmp/g').split()
    check_eq((line[0], line[2], line[3]), ('-rw-r--r--', 'bob', 'bob'))


def test_curl(vm):
    check_in('c3os-net-test', vm.out('curl -s %s' % vm.url, timeout=30))
    vm.out('curl -fsSL -o /tmp/page %s' % vm.url, timeout=30)
    check_in('c3os-net-test', vm.out('cat /tmp/page'))
    head = vm.out('curl -sI %s' % vm.url, timeout=30)
    check_in('200', head, "the status line of HEAD")
    check_in('X-Test: head', head)
    check_eq(vm.out('curl -s -H "X-Kind: form" -d a=1 -d b=2 %s' % vm.url, timeout=30), 'POST form [a=1&b=2]\n')
    check_eq(vm.out('curl -s %smoved' % vm.url, timeout=30), '', "a redirect is not followed without -L")
    check_in('c3os-net-test', vm.out('curl -sL %smoved' % vm.url, timeout=30))
    vm.out('echo old > /tmp/kept')
    check_eq(vm.sh('curl -sf %smissing -o /tmp/kept' % vm.url, timeout=30)[0], 22)
    check_eq(vm.out('cat /tmp/kept'), 'old\n', "a failed transfer leaves the file")
    check_eq(vm.sh('curl -k %s' % vm.url)[0], 2, "-k is refused")
    check_eq(vm.sh('curl')[0], 2, "no URL")
    check_eq(vm.sh('curl -s http://no-such-host.invalid/', timeout=30)[0], 6, "a name that does not resolve")
    check_eq(vm.sh('curl -s ftp://example.com/')[0], 1, "a scheme that is not supported")


def test_kill_during_network_calls(vm):
    check(getattr(vm, 'url', None), "the network of this machine did not come up (previous test)")
    rounds = int(os.environ.get('C3_NET_KILL_ROUNDS', '40'))
    base = _settled(vm)[0]
    for i in range(rounds):
        st, out = vm.sh('sh -c "while true; do wget %s -O /dev/null; done" &' % vm.url)
        m = re.search(r'\[(\d+)\]', out)
        check(st == 0 and m, "round %d: could not start the fetch loop: %r" % (i, out))
        time.sleep(0.05 + (i % 6) * 0.04)                # somewhere in resolve, connect, send or receive
        vm.sh('kill %s' % m.group(1), ok=True)
        wait_for(lambda: vm.ended(int(m.group(1))), 8, step=0.05, what="the fetch loop of round %d to end" % i)
        for p, n in vm.tasks().items():                  # a wget the loop had started
            if n == 'wget':
                vm.sh('kill %d' % p)
        if i % 10 == 9:
            check_in('c3os-net-test', vm.sh('wget %s -O -' % vm.url, timeout=30)[1],
                     "the network stopped answering after %d kills" % (i + 1))
    check_in('c3os-net-test', vm.sh('wget %s -O -' % vm.url, timeout=30)[1], "a fetch after %d kills" % rounds)
    st, out = vm.sh('ping -c 2 %s' % vm.arch.HOST_ADDR, timeout=30)
    check_eq(st, 0, "ping after the kills: %r" % out)
    used = _settled(vm)[0]
    vm.note("%d network tasks killed: heap %+d bytes" % (rounds, used - base))
    check(abs(used - base) <= 4096, "the heap holds %d bytes more after %d killed network tasks" % (used - base, rounds))


test_kill_during_network_calls.timeout = 300
test_kill_during_network_calls.known_bug = "NET-1"


def test_network_cleanup(vm):
    srv = getattr(vm, 'srv', None)
    if srv:
        srv.shutdown()
    vm.stop()
