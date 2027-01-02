"""A port for an app (docs/network/firewall.md, "Ports of apps"), the whole way: an installed third-party app asks,
the user answers permd's prompt, the port opens to the local network only, and closes again with the app.

The test is the whole network, as in 22_raw_packets: it can send connection requests from an address of the
local network (10.0.2.2) and from one far away, and sees what the guest answers.
"""
import importlib.util
import os
import random
import time
from c3test import *

BOOT = False
_spec = importlib.util.spec_from_file_location('raw_packets', os.path.join(os.path.dirname(__file__), '22_raw_packets.py'))
net = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(net)

FAR = bytes((198, 51, 100, 7))


def _knock(vm, port, src=net.ME_IP, keep=False):
    """A connection request: (our port, was it answered)."""
    ours = random.randrange(20000, 60000)
    for _ in range(3):
        vm.peer.ip(6, net._tcp(ours, port, 0x02, src=src), src=src)
        time.sleep(0.4)
        if ours in vm.peer.synacks:
            if not keep:                                # the demo never accepts: leave its queue free
                vm.peer.ip(6, net._tcp(ours, port, 0x04, src=src, seq=1001), src=src)
            return ours, True
    return ours, False


def _status(vm):
    return vm.out('firewall status')


def _as_user(vm, command):
    """Run a command as the account at the screen: only its apps are asked questions."""
    m = vm.mark()
    vm.send('su %s\r' % vm.desktop_user)
    vm.expect(r'\$ ', 10, mark=m)
    vm.sh(command)
    m = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=m)


def _talk(vm):
    """`demo talk` as the account that was given the network: what it printed."""
    m = vm.mark()
    vm.send('su %s\r' % vm.desktop_user)
    vm.expect(r'\$ ', 10, mark=m)
    said = vm.sh('demo talk %d' % net.ECHO_PORT)[1]
    m = vm.mark()
    vm.send('exit\r')
    vm.expect(r'# ', 10, mark=m)
    return said


def _allow(vm, app, permission):
    vm.out('sandbox allow %s %s %s' % (app, permission, vm.desktop_user))


def _serve(vm, port, answer=None, app='demo'):
    """Start the demo app as a server. answer: the button to press in the prompt, None if none may appear."""
    mark = vm.mark()
    _as_user(vm, '%s serve %d &' % (app, port))
    if answer:
        vm.wait_window('Permission', timeout=20)
        vm.wait_text('local network', exact=False)
        check(not port or vm.has_text(str(port), exact=False), "the prompt does not name port %d" % port)
        time.sleep(0.7)                                 # its buttons are not armed at once
        vm.click_text(answer)
    said = vm.expect(r'serve %d: ([^\r\n]+)' % port, 20, mark=mark, what="the app's report").group(1).strip()
    check(vm.window('Permission') is None, "a prompt is on the screen")
    return said


def _stop_demo(vm, app='demo'):
    for pid, name in vm.tasks().items():
        if name == app:
            vm.sh('kill %d' % pid)
    wait_for(lambda: app not in vm.tasks().values(), 10, what="the %s app to end" % app)


def test_setup(vm):
    vm.peer = net.Peer()
    vm.extra_args = vm.peer.qemu_args()
    vm.boot(fresh_disk=True, timeout=90)
    wait_for(lambda: '10.0.2.15' in vm.out('ifconfig'), 40, step=1, what="the address from our DHCP answer")
    vm.need_hooks()
    vm.out('service enable httpd; service start httpd')
    vm.out('sandbox install sandboxdemo demo Demo')
    _allow(vm, 'demo', 'network')


test_setup.timeout = 180


def test_the_user_says_yes(vm):
    check(not _knock(vm, 7000)[1], "port 7000 is open before anybody asked")
    check_eq(_serve(vm, 7000, 'Allow'), 'open 7000', "what the app was told")
    check_in('open: demo 7000/tcp from lan', _status(vm), "the opening")
    check_in('app: demo may open 7000/tcp to lan', _status(vm), "the stored yes")
    check(_knock(vm, 7000)[1], "no answer from the local network")
    check(not _knock(vm, 7000, FAR)[1], "a third-party app was reached from far away")


test_the_user_says_yes.timeout = 90


def test_local_network_only_with_the_firewall_off(vm):
    vm.out('firewall disable')
    try:
        check(_knock(vm, 80, FAR)[1], "the web server does not answer a far address with the firewall off")
        check(not _knock(vm, 7000, FAR)[1], "the app's socket was reached from far away with the firewall off")
        check(_knock(vm, 7000)[1], "no answer from the local network with the firewall off")
    finally:
        vm.out('firewall enable')


def test_nobody_else_gets_the_port(vm):
    st, out = vm.sh('sandboxdemo net listen 7000')
    check(st != 0, "another program could listen on the app's port: %r" % out)
    for port in (22, 80, 1023):
        check_eq(_serve(vm, port), 'refused', "a third party asking for port %d" % port)
        _stop_demo(vm)
    check(_knock(vm, 80)[1], "the web server stopped answering")


test_nobody_else_gets_the_port.timeout = 90


def test_two_apps_want_one_port(vm):
    vm.out('sandbox install sandboxdemo other Other')
    _allow(vm, 'other', 'network')
    check_eq(_serve(vm, 7000), 'open 7000', "the first app holds its port")
    check_eq(_serve(vm, 7000, app='other'), 'in-use', "a second app, told before anybody is asked")
    _stop_demo(vm, 'other')
    said = _serve(vm, 0, 'Allow', app='other')
    check(said.startswith('open ') and said != 'open 7000', "no free port: %r" % said)
    port = int(said.split()[1])
    check(port >= 49152 and _knock(vm, port)[1], "the free port %d does not answer" % port)
    _stop_demo(vm, 'other')
    check_eq(_serve(vm, 0, app='other'), said, "the same port again, without a question")
    _stop_demo(vm, 'other')
    _stop_demo(vm)


test_two_apps_want_one_port.timeout = 120


def test_the_port_closes_with_the_app(vm):
    _stop_demo(vm)
    wait_for(lambda: 'open: demo' not in _status(vm), 10, step=1, what="the opening to go away")
    check(not _knock(vm, 7000)[1], "the port still answers after the app ended")
    check_eq(_serve(vm, 7000), 'open 7000', "the second run: the stored yes, no prompt")


test_the_port_closes_with_the_app.timeout = 60


def test_switching_it_off_cuts_the_connection(vm):
    ours, answered = _knock(vm, 7000, keep=True)
    check(answered, "no connection to cut")
    vm.peer.ip(6, net._tcp(ours, 7000, 0x10, seq=1001, ack=vm.peer.seqs[ours] + 1))
    time.sleep(0.5)
    check(ours not in vm.peer.resets, "reset before anything was switched off")
    vm.out('sandbox deny demo net-listen %s' % vm.desktop_user)
    wait_for(lambda: ours in vm.peer.resets, 10, step=0.5, what="a reset of the open connection")
    check('open: demo' not in _status(vm) and 'app: demo' not in _status(vm), "the port or the yes is still there")
    check(not _knock(vm, 7000)[1], "the port still answers")
    _stop_demo(vm)


test_switching_it_off_cuts_the_connection.timeout = 60


def test_a_client_gets_its_answer(vm):
    """UDP connect then send, from an app that may not be reached at all: the answer still arrives, with the
    firewall on and off."""
    check_in('answered', _talk(vm), "the answer to a connected socket")
    vm.out('firewall disable')
    try:
        check_in('answered', _talk(vm), "the answer with the firewall off")
    finally:
        vm.out('firewall enable')


test_a_client_gets_its_answer.timeout = 60


def test_an_accepted_connection_is_cut_too(vm):
    """The listening socket is closed, the connection it gave is still there."""
    _allow(vm, 'demo', 'net-listen')
    mark = vm.mark()
    _as_user(vm, 'demo serve 7003 once &')
    vm.wait_window('Permission', timeout=20)
    time.sleep(0.7)
    vm.click_text('Allow')
    vm.expect(r'serve 7003: listening', 20, mark=mark)
    ours, answered = _knock(vm, 7003, keep=True)
    check(answered, "no connection")
    vm.peer.ip(6, net._tcp(ours, 7003, 0x10, seq=1001, ack=vm.peer.seqs[ours] + 1))
    vm.expect(r'serve 7003: open 7003', 20, mark=mark)
    check(ours not in vm.peer.resets, "reset before anything was switched off")
    vm.out('sandbox deny demo net-listen %s' % vm.desktop_user)
    wait_for(lambda: ours in vm.peer.resets, 10, step=0.5, what="a reset of the accepted connection")
    _stop_demo(vm)


test_an_accepted_connection_is_cut_too.timeout = 90


def test_an_id_that_starts_with_a_digit(vm):
    """Its stored yes is written and read again: the file is not taken for damaged."""
    vm.out('sandbox install sandboxdemo 7demo Seven')
    _allow(vm, '7demo', 'network')
    check_eq(_serve(vm, 7004, 'Allow', app='7demo'), 'open 7004', "what the app was told")
    _stop_demo(vm, '7demo')
    vm.out('firewall reload')
    check_in('app: 7demo may open 7004/tcp to lan', _status(vm), "the stored yes after reading the file again")
    check_in('app: other may open', _status(vm), "the other apps' stored yeses")


test_an_id_that_starts_with_a_digit.timeout = 90


def test_a_no_is_remembered(vm):
    _allow(vm, 'demo', 'net-listen')
    check_eq(_serve(vm, 7001, 'Deny'), 'refused', "after Deny")
    _stop_demo(vm)
    check_eq(_serve(vm, 7001), 'refused', "the same question again")
    _stop_demo(vm)
    check_eq(_serve(vm, 7002), 'refused', "another port right after a no: no question")
    _stop_demo(vm)
    check_eq(_serve(vm, 0), 'refused', "any free port right after a no: no question")
    _stop_demo(vm)
    vm.peer.stop = True


test_a_no_is_remembered.timeout = 90
