"""Folders shared on the local network (docs/network/sharing.md): the confinement of the server, the dialogs, and the
server itself as other machines use it, through a port that QEMU forwards on 127.0.0.1.

The screen is saved along the way (share-*.png in the output folder), to compare with the design.
"""
import hashlib
import http.client
import os
import re
import time
from c3test import *
from c3test import links
from c3test.vm import load_arch

BOOT = False
USER = 'tester'
PASSWORD = 'correct-horse-9'
PORT = int(os.environ.get('C3_SHARE_PORT', '56500'))
HOME = '/home/' + USER
BIG = bytes(range(256)) * 8192          # 2 MB


# ---------------------------------------------------------------- a client with Digest authentication
class Client:
    def __init__(self, user=USER, password=PASSWORD):
        self.user, self.password, self.nonce, self.count = user, password, None, 0
        self.realm = ''

    def raw(self, method, path, body=None, headers=None, encode_chunked=False):
        c = http.client.HTTPConnection('127.0.0.1', PORT, timeout=30)
        try:
            c.request(method, path, body=body, headers=headers or {}, encode_chunked=encode_chunked)
            r = c.getresponse()
            return r.status, dict((k.lower(), v) for k, v in r.getheaders()), r.read()
        finally:
            c.close()

    def authorization(self, method, path):
        def md5(s):
            return hashlib.md5(s.encode()).hexdigest()
        self.count += 1
        nc = '%08x' % self.count
        ha1 = md5('%s:%s:%s' % (self.user, self.realm, self.password))
        response = md5('%s:%s:%s:abc:auth:%s' % (ha1, self.nonce, nc, md5('%s:%s' % (method, path))))
        return ('Digest username="%s", realm="%s", nonce="%s", uri="%s", qop=auth, nc=%s, cnonce="abc", '
                'response="%s"' % (self.user, self.realm, self.nonce, path, nc, response))

    def __call__(self, method, path, body=None, headers=None, **kw):
        headers = dict(headers or {})
        if self.nonce is None:
            status, h, _ = self.raw('GET', path)
            check_eq(status, 401, 'an unsigned request')
            challenge = h.get('www-authenticate', '')
            check(challenge.startswith('Digest '), 'only Digest is offered: %r' % challenge)
            self.realm = re.search(r'realm="([^"]*)"', challenge).group(1)
            self.nonce = re.search(r'nonce="([^"]*)"', challenge).group(1)
        headers['Authorization'] = self.authorization(method, path)
        return self.raw(method, path, body, headers, **kw)


# ---------------------------------------------------------------- the machine
def _boot(vm):
    vm.sign_in = lambda: None               # the desktop belongs to an ordinary account here
    vm.extra_args = ['-netdev', 'user,id=n0,hostfwd=tcp:127.0.0.1:%d-:80' % PORT,
                     '-device', load_arch().NIC + ',netdev=n0']
    vm.boot(fresh_disk=True, timeout=120)
    vm.need_hooks()
    wait_for(lambda: '10.0.2.' in vm.out('ifconfig'), 30, step=1, what="an address from DHCP")
    vm.out('useradd %s' % USER)


def _desktop(vm):
    vm.out('session login %s -n' % USER)
    vm.desktop_user = USER
    vm.texts(1)                             # sets full redraw, as root, before the shell changes account
    m = vm.mark()
    vm.send('su %s\r' % USER)               # what is started from here runs as the account that shares
    vm.expect(r'[#$] ', 10, mark=m, what="the shell of %s" % USER)
    time.sleep(1)


def _shot(vm, name):
    vm.move(780, 580)                       # the pointer out of the picture
    time.sleep(0.8)
    vm.screendump('share-' + name)


def _dark(vm, name):
    vm.out('settings set ui.dark 1')
    time.sleep(1)
    _shot(vm, name + '-dark')
    vm.out('settings set ui.dark 0')
    time.sleep(1)


def _kernel_kb(vm):
    return int(re.search(r'KernelUsed:\s+(\d+)', vm.out('cat /proc/meminfo')).group(1))


def test_confinement(vm):
    _boot(vm)
    conf = HOME + '/conf'
    links.plant(vm, conf, {'rw/out': '../out', 'link': 'ro'},
                files={'ro/file': 'inside\n', 'ro/sub/file': 'x\n', 'out/file': 'outside\n', 'rw/keep': 'x\n',
                       'rw/.secret': 'x\n'})
    vm.out('chown -R %s %s' % (USER, HOME))
    uid = re.search(r'uid=(\d+)', vm.out('id %s' % USER)).group(1)
    m = vm.mark()
    vm.send('confinetest %s %s\r' % (conf, uid))
    r = vm.expect(r'confinetest: (\d+) checks, (\d+) failed', 120, mark=m, what="the end of confinetest")
    check('confinetest: FAIL' not in vm.since(m), vm.since(m))
    check_eq(r.group(2), '0', 'checks that failed')
    vm.note('%s checks from inside a confined process' % r.group(1))


def test_confinement_memory_is_returned(vm):
    uid = re.search(r'uid=(\d+)', vm.out('id %s' % USER)).group(1)
    once = 'confinetest %s/conf %s once' % (HOME, uid)

    def run(lines):
        for _ in range(lines):
            vm.out('; '.join([once] * 4), timeout=30)
    run(2)
    before = _kernel_kb(vm)
    run(50)                             # 200 processes: over 200 KB if each kept its list of folders
    grown = _kernel_kb(vm) - before
    check(grown < 100, 'the kernel heap grew by %d KB' % grown)
    vm.out('rm -r %s/conf' % HOME)


def test_share_from_files(vm):
    links.plant(vm, HOME + '/Pictures', {'etc': '/etc', 'out': '../secret.txt'},
                files={'hello.txt': 'hello from the guest\n', '.hidden': 'no\n', 'sub/deep.txt': 'deep\n'})
    vm.out('echo private > %s/secret.txt; mkdir -p %s/Music; chown -R %s %s' % (HOME, HOME, USER, HOME))
    vm.out('mkdir -p /tmp/mine; chown %s /tmp/mine' % USER)    # the account's own, outside its home
    _desktop(vm)
    w = vm.launch('explorer %s' % HOME, 'Files')
    t = vm.wait_text('Pictures', w, nth=-1, timeout=20)
    vm.click(*t.center, button='right')
    vm.wait_text('Share...')
    _shot(vm, '1-menu')
    vm.click_text('Share...')
    vm.wait_text('Share Pictures')
    vm.wait_text('Generate')
    vm.wait_window('Share')                         # a window of its own, not a sheet in Files
    label = vm.find_text('Password')
    vm.click(label.center[0] + 190, label.center[1])
    vm.type(PASSWORD)
    _shot(vm, '2-dialog')
    _dark(vm, '2-dialog')
    vm.click_text('Share', w, nth=-1)
    vm.wait_text('Pictures is shared', timeout=20)
    vm.wait_text('Copy address')
    _shot(vm, '3-shared')
    _dark(vm, '3-shared')
    vm.click_text('Done')
    vm.close_window(w)


def _refused(vm, parent, folder, message, name):
    w = vm.launch('explorer %s' % parent, 'Files')
    t = vm.wait_text(folder, w, nth=-1, timeout=20)
    vm.click(*t.center, button='right')
    vm.click_text('Share...')
    vm.wait_text('Share %s' % folder)
    label = vm.find_text('Password')
    vm.click(label.center[0] + 190, label.center[1])
    vm.type(PASSWORD)
    vm.click_text('Share', w, nth=-1)
    vm.wait_text(message, timeout=20)
    _shot(vm, name)
    vm.click_text('Cancel')
    vm.close_window(w)


def test_refused_folders(vm):
    _refused(vm, HOME + '/Pictures', 'sub', 'It overlaps a folder that is already shared.', '3b-nested')
    _refused(vm, '/tmp', 'mine', "This folder can't be shared.", '3c-system')


def test_a_missing_folder_is_skipped(vm):
    w = vm.launch('explorer %s' % HOME, 'Files')
    t = vm.wait_text('Music', w, nth=-1, timeout=20)
    vm.click(*t.center, button='right')
    vm.click_text('Share...')
    vm.wait_text('Share Music')
    label = vm.find_text('Password')
    vm.click(label.center[0] + 190, label.center[1])
    vm.type(PASSWORD)
    vm.click_text('Share', w, nth=-1)
    vm.wait_text('Music is shared', timeout=20)
    vm.click_text('Done')
    vm.close_window(w)

    def status(path):                                   # unsigned: 401 for a share, 404 for none; no visit is recorded
        return (_try(lambda: Client().raw('GET', path)) or [0])[0]
    wait_for(lambda: status('/Music/') == 401, 30, step=1, what="the second folder to be served")
    # the folder goes away under its share; the list is read again as the server starts
    vm.out('mv %s/Music %s/Tunes' % (HOME, HOME))
    w = vm.launch('prefs sharing', 'System Settings')
    vm.wait_text('Shared folders', w, timeout=20)
    vm.click_text('Read and write', w, nth=-1)          # any change to Pictures, the first row, restarts the server
    wait_for(lambda: status('/Pictures/') == 401 and status('/Music/') == 404, 30, step=1,
             what="the other folder to be served without the missing one")
    wait_for(lambda: vm.find_text('Music', w) is None, 10, what="its row to go")
    vm.click_text('Read only', w, nth=-1)               # back, for the tests below
    vm.close_window(w)


def test_read_only(vm):
    client = Client()
    status, _, page = wait_for(lambda: _try(lambda: client('GET', '/Pictures/')), 30, step=1,
                               what="the server to answer")
    check_eq(status, 200, 'the folder as a page')
    with open(os.path.join(vm.outdir, 'share-web.html'), 'wb') as f:
        f.write(page)
    check(b'hello.txt' in page and b'Read only' in page and b'Upload' not in page, page[:400])
    check(b'.hidden' not in page and b'etc' not in page.split(b'<ul>')[1], 'hidden names and links are not listed')
    status, h, data = client('GET', '/Pictures/hello.txt')
    check_eq((status, data), (200, b'hello from the guest\n'), 'a file')
    check(h.get('content-disposition') == 'attachment', h)
    status, _, data = client('GET', '/Pictures/hello.txt', headers={'Range': 'bytes=6-9'})
    check_eq((status, data), (206, b'from'), 'a range')
    for method, path, body in (('PUT', '/Pictures/new', b'x'), ('DELETE', '/Pictures/hello.txt', None),
                               ('MKCOL', '/Pictures/d', None), ('LOCK', '/Pictures/hello.txt', b'')):
        check_eq(client(method, path, body)[0], 403, method + ' on a read-only share')
    for path in ('/Pictures/.hidden', '/Pictures/etc/passwd', '/Pictures/out', '/Nothing/'):
        status, _, data = client('GET', path)
        check(status in (403, 404) and b'private' not in data and b'root:' not in data, '%s: %d' % (path, status))
    check_eq(client.raw('GET', '/Pictures/%2e%2e/secret.txt')[0], 400, 'a path with ..')
    check_eq(client.raw('GET', '/')[0], 404, 'no list of the shares')
    status = client.raw('GET', '/Pictures/', headers={'Authorization': 'Basic dGVzdGVyOmNvcnJlY3QtaG9yc2UtOQ=='})[0]
    check_eq(status, 401, 'Basic is not accepted')
    # a request heard again is refused
    heard = client.authorization('GET', '/Pictures/')
    check_eq(client.raw('GET', '/Pictures/', headers={'Authorization': heard})[0], 200, 'the first time')
    check_eq(client.raw('GET', '/Pictures/', headers={'Authorization': heard})[0], 401, 'the second time')


def _try(fn):
    try:
        return fn()
    except (OSError, http.client.HTTPException):
        return None


def test_read_and_write(vm):
    w = vm.launch('prefs sharing', 'System Settings')
    vm.wait_text('Shared folders', w, timeout=20)
    _shot(vm, '4-settings-read-only')
    vm.click_text('Read and write', w, nth=-1)
    client = Client()

    def upload():
        client.nonce = None         # the server may have started again with the new access: ask for its nonce anew
        return (_try(lambda: client('PUT', '/Pictures/new.bin', BIG)) or [0])[0] in (201, 204)
    wait_for(upload, 30, step=1, what="an upload")
    status, _, data = client('GET', '/Pictures/new.bin')
    check(status == 200 and data == BIG, 'what was uploaded comes back: %d, %d bytes' % (status, len(data)))
    check_eq(client('PUT', '/Pictures/chunked.txt', iter([b'in ', b'chunks']), encode_chunked=True,
                    headers={'Transfer-Encoding': 'chunked'})[0], 201, 'a chunked upload, as Finder sends it')
    check_eq(client('GET', '/Pictures/chunked.txt')[2], b'in chunks', 'its content')
    status, _, xml = client('PROPFIND', '/Pictures/', headers={'Depth': '1'})
    check(status == 207 and b'chunked.txt' in xml and b'<D:collection/>' in xml, (status, xml[:600]))
    status, h, _ = client('LOCK', '/Pictures/locked.txt', b'<?xml version="1.0"?><D:lockinfo xmlns:D="DAV:"/>')
    check(status == 201 and h.get('lock-token', '').startswith('<opaquelocktoken:'), (status, h))
    check_eq(client('UNLOCK', '/Pictures/locked.txt', headers={'Lock-Token': h['lock-token']})[0], 204, 'UNLOCK')
    check_eq(client('PUT', '/Pictures/._chunked.txt', b'apple')[0], 201, 'what Finder writes beside a file')
    check_eq(client('GET', '/Pictures/._chunked.txt')[0], 404, 'is not kept')
    check_eq(client('MKCOL', '/Pictures/made')[0], 201, 'MKCOL')
    destination = {'Destination': 'http://127.0.0.1:%d/Pictures/made/moved.txt' % PORT}
    check_eq(client('MOVE', '/Pictures/chunked.txt', headers=destination)[0], 201, 'MOVE')
    destination = {'Destination': '/Pictures/copy'}
    check_eq(client('COPY', '/Pictures/made', headers=destination)[0], 201, 'COPY')
    check_eq(client('GET', '/Pictures/copy/moved.txt')[2], b'in chunks', 'the copy')
    check_eq(client('DELETE', '/Pictures/made')[0], 204, 'DELETE of a folder')
    check_eq(client('DELETE', '/Pictures')[0], 403, 'the share itself stays')
    check_eq(client('PUT', '/Pictures/etc/x', b'x')[0] in (403, 404, 409), True, 'no write through a link')
    check_eq(client('PUT', '/Pictures/' + 'n' * 200, b'x')[0], 414, 'a path too long')
    out = vm.out('ls -la %s/Pictures' % HOME)
    check('.part' not in out, 'no temporary file is left:\n' + out)
    check('tester' in vm.out('ls -l %s/Pictures/new.bin' % HOME), 'files belong to the account that shares')
    _shot(vm, '5-settings-used')
    vm.click_text('Change...', w)
    vm.wait_text('New password for Pictures')
    _shot(vm, '5b-new-password')
    vm.click_text('Cancel')
    vm.click_text('Stop sharing', w)
    vm.wait_text('Stop sharing Pictures?')
    _shot(vm, '5c-stop-sharing')
    vm.click_text('Cancel')


def test_wrong_passwords_wait(vm):
    client = Client(password='not-the-password')
    seen = [client('GET', '/Pictures/')[0] for _ in range(8)]
    check(seen[0] == 401 and 429 in seen, seen)
    time.sleep(10)


def test_bar_and_stop(vm):
    info = vm.wininfo()[1]
    cell = (info['bell'][0] - 24, info['bell'][1])
    vm.click(*cell)
    vm.wait_text('Shared folders')
    vm.wait_text('Stop all sharing')
    _shot(vm, '6-bar')
    vm.click_text('Stop all sharing')
    wait_for(lambda: _try(lambda: Client().raw('GET', '/Pictures/')) is None, 20, step=1,
             what="the port to close")
    w = vm.window('System Settings') or vm.launch('prefs sharing', 'System Settings')
    _shot(vm, '7-settings-off')
    check(vm.find_text('Share folders on this network', w) is not None, 'the page stays')
    check(vm.find_text('Pictures', w) is not None, 'the list stays')
    check(vm.find_text('now', w) is None, 'no visitor is here while sharing is off')
    vm.out('settings set ui.dark 1')
    _shot(vm, '8-settings-dark')
    vm.out('settings set ui.dark 0')
    time.sleep(1)
    while vm.find_text('Stop sharing', w) is not None:
        vm.click_text('Stop sharing', w)
        cancel = vm.wait_text('Cancel')             # the question's buttons stand in one row
        time.sleep(0.5)
        vm.click(*next(t.center for t in vm.texts() if t.s == 'Stop sharing' and t.y == cancel.y))
        time.sleep(1)
    vm.wait_text('No shared folders', w)
    _shot(vm, '9-settings-empty')
