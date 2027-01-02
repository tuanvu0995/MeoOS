"""The web server against bad requests and slow clients, and the inbound firewall (docs/network/firewall.md; replaces the HTTP and
firewall checks of the removed security scripts).

The test's computer reaches the guest through a port that QEMU forwards on 127.0.0.1; the guest sees these
connections as coming from 10.0.2.2.
"""
import random
import re
import socket
import time
from c3test import *
from c3test.vm import load_arch

BOOT = False
PAGE = 'hello-from-the-guest\n'


def _free_port():
    with socket.socket() as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def _connect(vm, timeout=10):
    """Connect through QEMU's forwarded port. It resets a connection that the guest has no room for yet, for
    instance while earlier ones are still being closed: try again for a while."""
    end = time.time() + 10
    while True:
        try:
            return socket.create_connection(('127.0.0.1', vm.web_port), timeout=timeout)
        except ConnectionError:
            if time.time() > end:
                raise
            time.sleep(0.5)


def _ask(vm, request, timeout=15):
    """Send these bytes, return everything the server sends back (empty: it closed without an answer)."""
    with _connect(vm, timeout) as s:
        got = b''
        try:
            s.sendall(request)
            while True:
                chunk = s.recv(4096)
                if not chunk:
                    break
                got += chunk
        except (ConnectionError, socket.timeout):
            pass
        return got


def _get(vm, path, timeout=15):
    return _ask(vm, b'GET ' + path + b' HTTP/1.0\r\nHost: guest\r\n\r\n', timeout)


def _status(answer):
    return answer.split(b'\r\n', 1)[0].decode('latin1') if answer else ''


def _serves(vm, what):
    answer = wait_for(lambda: (lambda a: a if b'200 OK' in a else None)(_get(vm, b'/page.txt')), 20,
                      what="the web server to answer " + what)
    check(PAGE.encode() in answer, "%s: wrong page: %r" % (what, answer[:200]))


def _no_fault(vm, mark):
    log = vm.since(mark)
    check('EXCEPTION' not in log and 'panic' not in log.lower(), "a fault on the console:\n%s" % log[-600:])


def test_web_server_serves_a_page(vm):
    vm.web_port, vm.lo_port = _free_port(), _free_port()
    vm.extra_args = ['-netdev', 'user,id=n0,hostfwd=tcp:127.0.0.1:%d-:80,hostfwd=tcp:127.0.0.1:%d-:7070' % (vm.web_port, vm.lo_port),
                     '-device', load_arch().NIC + ',netdev=n0']
    vm.boot(fresh_disk=True, timeout=90)
    wait_for(lambda: '10.0.2.' in vm.out('ifconfig'), 30, step=1, what="an address from DHCP")
    vm.out('mkdir -p /var/www; echo %s > /var/www/page.txt' % PAGE.strip())
    vm.out('service enable httpd; service start httpd')
    _serves(vm, "for the first time")


test_web_server_serves_a_page.timeout = 150


def test_nothing_outside_the_web_folder(vm):
    mark = vm.mark()
    for path in (b'/../etc/shadow', b'/../../etc/shadow', b'/a/../../etc/shadow', b'//etc/shadow', b'/./../etc/passwd',
                 b'/%2e%2e/etc/shadow', b'/..%2fetc%2fshadow', b'/proc/../../etc/shadow', b'etc/shadow'):
        answer = _get(vm, path)
        check(b'root:' not in answer, "%r gave away an account file: %r" % (path, answer[:200]))
        check(_status(answer).startswith('HTTP/1.0 4'), "%r was answered %r, not refused" % (path, answer[:200]))
    _serves(vm, "after the path tricks")
    _no_fault(vm, mark)


def test_loopback_is_for_this_machine_alone(vm):
    """A listener on 127.0.0.1 is reached from the machine itself, not through a forwarded port (docs/network/firewall.md)."""
    vm.out('socktest loopback 7070 6 > /tmp/lo.txt 2>&1 &')
    wait_for(lambda: 'listening' in vm.out('cat /tmp/lo.txt'), 20, step=0.5, what="socktest to listen")
    try:
        with socket.create_connection(('127.0.0.1', vm.lo_port), timeout=5) as s:
            s.settimeout(5)
            check(s.recv(16) == b'', "a connection from outside got through")
    except (ConnectionError, socket.timeout):
        pass
    out = wait_for(lambda: (lambda t: t if 'nobody from outside' in t else None)(vm.out('cat /tmp/lo.txt')), 20,
                   step=1, what="socktest to finish")
    check('FAIL' not in out, "loopback:\n" + out)


def test_bad_requests_are_refused(vm):
    mark = vm.mark()
    cases = (
        (b'NOSPACE\r\n\r\n', '400'),
        (b'GET /page.txt\x00hidden HTTP/1.0\r\n\r\n', '400'),
        (b'DELETE /page.txt HTTP/1.0\r\n\r\n', '405'),
        (b'POST /page.txt HTTP/1.0\r\nContent-Length: 5\r\n\r\nhello', '405'),
        (b'GET /page.txt HTTP/1.0\r\nContent-Length: 999999999\r\n\r\n', '413'),
        (b'GET /page.txt HTTP/1.0\r\nContent-Length: -1\r\n\r\n', '413'),
        (b'GET /page.txt HTTP/1.0\r\nContent-Length: 3\r\nContent-Length: 7\r\n\r\nabcdefg', '413'),
        (b'GET /page.txt HTTP/1.0\r\nX-Long: ' + b'a' * 3000 + b'\r\n\r\n', '431'),
        (b'GET /' + b'a' * 600 + b' HTTP/1.0\r\n\r\n', None),                 # any refusal
    )
    for request, code in cases:
        status = _status(_ask(vm, request))
        check(status and '200' not in status and (code is None or code in status),
              "%r... was answered %r" % (request[:60], status))
    rng = random.Random(7)
    for _ in range(40):                                     # noise: refused or dropped, never a crash
        _ask(vm, bytes(rng.randrange(256) for _ in range(rng.randrange(1, 900))) + b'\r\n\r\n', timeout=10)
    _serves(vm, "after the bad requests")
    _no_fault(vm, mark)


test_bad_requests_are_refused.timeout = 180


def test_idle_and_slow_clients_do_not_block_the_server(vm):
    """There are three workers. A client that says nothing is let go after 2 s, a slow one after 8 s."""
    mark = vm.mark()
    idle = [_connect(vm) for _ in range(6)]
    try:
        start = time.time()
        _serves(vm, "while six clients say nothing")
        check(time.time() - start < 15, "a page took %.0f s behind idle connections" % (time.time() - start))
    finally:
        for s in idle:
            s.close()
    with _connect(vm, 30) as slow:
        start, closed = time.time(), False
        slow.sendall(b'GET /page.txt HTTP/1.0\r\n')
        slow.settimeout(1.0)
        while time.time() - start < 25 and not closed:
            try:
                slow.sendall(b'X')                          # one byte a second: never idle, never done
                closed = slow.recv(400) != b''              # the refusal
            except socket.timeout:
                continue
            except ConnectionError:
                closed = True
        check(closed, "a client sending one byte a second was still served after 25 s")
    _serves(vm, "after the slow client")
    _no_fault(vm, mark)


test_idle_and_slow_clients_do_not_block_the_server.timeout = 120


def _rules(vm, *rules):
    """The firewall enabled with exactly these rules (words of the firewall command)."""
    vm.out('rm -f /etc/firewall.conf; true')
    vm.out('firewall reload')
    for rule in rules:
        vm.out('firewall %s' % rule)


def _refused_over_limit(vm):
    """How many connections the guest has refused for the per-source limit."""
    return int(re.search(r'Over limit: (\d+)', vm.out('firewall')).group(1))


def test_firewall_limits_connections_per_source(vm):
    """Keep this before the tests that deny the web server. The guest drops a denied connection's first packet, but
    QEMU repeats it for over a minute, so it can arrive during a later test and count against the limit."""
    _rules(vm, 'limit 2')
    time.sleep(2.5)                                       # the connections of the tests above are gone
    refused = _refused_over_limit(vm)
    for round_number in (1, 2):                           # the second round: closed connections free their places
        held = []
        try:
            for _ in range(2):
                s = _connect(vm)
                held.append(s)
                s.sendall(b'GET /page.txt HTTP/1.0\r\n')   # unfinished: stays open
                time.sleep(0.5)                           # QEMU resets connections made faster than it takes them
            check_eq(_get(vm, b'/page.txt', timeout=8), b'', "a third connection from one address with limit 2")
            for s in held:                                # the two within the limit are served
                s.sendall(b'\r\n')
                answer = b''.join(iter(lambda: s.recv(4096), b''))
                check(PAGE.encode() in answer, "a connection within the limit got %r" % answer[:200])
        finally:
            for s in held:
                s.close()
        check_eq(_refused_over_limit(vm), refused + round_number, "connections refused for the limit")
        time.sleep(0.5)
    _rules(vm, 'limit 8')
    _serves(vm, "with the normal limit again")


test_firewall_limits_connections_per_source.timeout = 120


def test_firewall_rules_first_match_wins(vm):
    _rules(vm)
    _serves(vm, "with no rule: an enabled service is open to the local network")
    check_in('open: httpd 80/tcp from lan', vm.out('firewall status'), "the opened services")
    _rules(vm, 'deny 80')
    check_eq(_get(vm, b'/page.txt', timeout=8), b'', "the answer to a denied address")
    check(re.search(r'Dropped: [1-9]', vm.out('firewall')), "dropped connections are not counted")
    _rules(vm, 'allow from 10.0.2.2 to 80/tcp', 'deny from any')
    _serves(vm, "with an allow rule before the deny rule")
    _rules(vm, 'deny from 10.0.2.0/24', 'allow from 10.0.2.2 to 80')
    check_eq(_get(vm, b'/page.txt', timeout=8), b'', "the answer when the deny rule comes first")
    _rules(vm, 'deny from lan to httpd')
    check_eq(_get(vm, b'/page.txt', timeout=8), b'', "the answer with the service denied by name")
    vm.out('firewall delete 1')
    _serves(vm, "with the rule deleted")
    _rules(vm, 'deny 22')
    _serves(vm, "with a rule for another port only")
    _rules(vm, 'deny from any')
    vm.out('firewall disable')
    _serves(vm, "with the firewall disabled")


test_firewall_rules_first_match_wins.timeout = 180


def test_short_names_of_services(vm):
    for typed, shown in (('allow ssh', 'allow from any to sshd'), ('deny from lan to http', 'deny from lan to httpd')):
        vm.out('firewall %s' % typed)
        check_in(shown, vm.out('firewall status'), "the rule of '%s'" % typed)
        vm.out('firewall delete %d' % len(re.findall(r'^\[', vm.out('firewall status'), re.M)))


def test_a_damaged_rule_file_does_not_open_the_machine(vm):
    _rules(vm)
    vm.out('echo enabled no > /etc/firewall.conf')
    vm.out('echo nonsense >> /etc/firewall.conf')
    vm.out('echo deny 80 >> /etc/firewall.conf')
    vm.out('firewall reload')
    check_in('Status: active', vm.out('firewall'), "a damaged file")
    check_eq(_get(vm, b'/page.txt', timeout=8), b'', "the deny rule of a damaged file")
    vm.out('rm -f /etc/firewall.conf.damaged; true')
    vm.out('firewall allow 1234')
    check_in('nonsense', vm.out('cat /etc/firewall.conf.damaged'), "the copy of the damaged file")
    check('nonsense' not in vm.out('cat /etc/firewall.conf'), "the new file is not the damaged one")
    _rules(vm)


test_a_damaged_rule_file_does_not_open_the_machine.timeout = 90


def test_rules_survive_a_reboot(vm):
    _rules(vm, 'deny 80')
    vm.reboot(timeout=90)
    check_in('deny from any to 80', vm.out('firewall'), "the rule after a reboot")
    wait_for(lambda: '10.0.2.' in vm.out('ifconfig'), 30, step=1, what="an address from DHCP")
    vm.out('service start httpd', timeout=30)
    check_eq(_get(vm, b'/page.txt', timeout=8), b'', "the rule in force after a reboot")
    _rules(vm)


test_rules_survive_a_reboot.timeout = 180


def test_only_root_sees_and_changes_the_rules(vm):
    vm.out('useradd bob')
    m = vm.mark()
    vm.send('su bob\r')
    vm.expect(r'\$ ', 10, mark=m)
    try:
        for command in ('firewall', 'firewall disable', 'firewall allow 22', 'echo enabled no > /etc/firewall.conf',
                        'service stop httpd'):
            check(vm.sh(command)[0] != 0, "an ordinary user could run %r" % command)
    finally:
        m = vm.mark()
        vm.send('exit\r')
        vm.expect(r'# ', 10, mark=m)
