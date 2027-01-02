"""Work that the system does as root over folders that others control does not go through a symbolic link
planted there (docs/system/links-design.md section 5). Each test plants links to /root/victim, or into it, lets the
system do the work and then finds the victim as it was."""
import time
from c3test import *
from c3test.links import plant


def _state(vm):
    return vm.out('ls -ld /root/victim; ls -ld /root/victim/secret; ls -a /root/victim; cat /root/victim/secret')


def _victim(vm):
    vm.out('mkdir -p /root/victim; chmod 700 /root/victim; echo keep > /root/victim/secret; '
           'chmod 600 /root/victim/secret')
    return _state(vm)


def _unchanged(vm, before, what):
    check_eq(_state(vm), before, "the victim after " + what)


def _sign_in(vm, user):
    vm.sh('session logout')
    vm.sh('session login %s -n' % user)
    time.sleep(2)


def test_account_folders(vm):
    before = _victim(vm)
    vm.out('useradd alice')
    vm.out('rm -r /home/alice/Documents')
    plant(vm, '/home', {'newbie': '/root/victim', 'alice/Documents': '/root/victim'})
    vm.sh('useradd newbie')
    _sign_in(vm, 'alice')                           # makes what is missing of the home, as root
    _unchanged(vm, before, "making home folders")
    check_in('lrwxrwxrwx', vm.out('ls -l /home/alice'))


def test_recursive_chown_and_chmod(vm):
    before = _victim(vm)
    vm.out('mkdir -p /root/tree; echo x > /root/tree/plain')
    plant(vm, '/root/tree', {'folder': '/root/victim', 'file': '/root/victim/secret'})
    vm.out('chown -R alice /root/tree')
    vm.out('chmod -R 777 /root/tree')
    check_in('alice', vm.out('ls -l /root/tree/plain'))
    _unchanged(vm, before, "chown -R and chmod -R")


def test_app_data_removal(vm):
    before = _victim(vm)
    vm.out('useradd bob')
    vm.out('mkdir -p /home/alice/.appdata /home/bob/.appdata/org-example-a')
    plant(vm, '/home', {'alice/.appdata/org-example-a': '/root/victim',
                        'bob/.appdata/org-example-a/inner': '/root/victim'})
    vm.out('sandbox purge org-example-a')
    check('org-example-a' not in vm.out('ls -a /home/alice/.appdata') + vm.out('ls -a /home/bob/.appdata'),
          "the app data is still there")
    _unchanged(vm, before, "removing app data")


def test_package_leftovers(vm):
    before = _victim(vm)
    plant(vm, '/data', {'apps/.staging-org-example-a/inner': '/root/victim',
                        'apps/.trash-org-example-b/inner': '/root/victim'})
    wait_for(lambda: 'org-example' not in vm.out('ls -a /data/apps'), 10, what="the package clean-up")
    _unchanged(vm, before, "removing what a package left")


def test_database_writes(vm):
    before = _victim(vm)
    vm.out('useradd carol')
    vm.out('sandbox install counter org-example-c')
    plant(vm, '/etc', {name: '/root/victim/secret' for name in ('passwd.new', 'sandbox.db.new',
                                                               'services.off.new')})
    status, out = vm.sh('userdel carol')
    check(status != 0, "an account was removed although the new database could not be written: " + out)
    vm.out('id carol')
    check(vm.sh('service disable syslogd')[0] != 0, "a switch was saved through a link")     # it is on
    vm.sh('sandbox allow org-example-c documents')
    _unchanged(vm, before, "writing the account, switch and permission databases")
    vm.sh('rm /etc/passwd.new /etc/sandbox.db.new /etc/services.off.new')


def test_settings(vm):
    before = _victim(vm)
    vm.sh('rm /etc/settings.conf')
    plant(vm, '/etc', {'settings.conf': '/root/victim/secret', 'settings.conf.new': '/root/victim/secret'})
    _sign_in(vm, 'alice')                           # remembers who signed in: a setting is saved
    wait_for(lambda: vm.out('ls -l /etc/settings.conf').startswith('-'), 10, what="the settings file")
    _unchanged(vm, before, "saving settings")


def test_logs(vm):
    before = _victim(vm)
    vm.sh('rm /var/log/messages')
    vm.sh('rm -r /var/log/services/httpd')
    vm.out('mkdir -p /var/log/services')
    plant(vm, '/var/log', {'messages': '/root/victim/secret', 'services/httpd': '/root/victim'})
    vm.sh('service enable httpd')
    vm.sh('service start httpd')
    time.sleep(4)                                   # the system log and the service's are written
    _unchanged(vm, before, "writing logs")


def test_services_and_login_items(vm):
    _victim(vm)
    vm.out('echo "exec = sleep" > /root/victim/evil.svc; echo "args = 300" >> /root/victim/evil.svc; '
           'echo "start = boot" >> /root/victim/evil.svc')
    vm.out('echo counter > /root/victim/items; chown alice /root/victim/items')
    vm.out('mkdir -p /etc/services.d')
    before = _state(vm)
    plant(vm, '/', {'etc/services.d/evil.svc': '/root/victim/evil.svc',
                    'home/alice/.login-items': '/root/victim/items'})
    check(vm.sh('service status evil')[0] != 0, "a linked service definition was read")
    _sign_in(vm, 'alice')
    time.sleep(3)
    check('counter' not in vm.out('ps'), "the program of a linked .login-items was started")
    _unchanged(vm, before, "reading services and login items")


def test_vault_removal(vm):
    before = _victim(vm)
    uid = vm.out('id bob').split('uid=')[1].split('(')[0].split()[0]
    plant(vm, '/data/keyapp', {uid + '/vault.tmp': '/root/victim/secret'})
    vm.sh('userdel --delete-secrets bob')
    _unchanged(vm, before, "removing a vault")


def test_trash(vm):
    before = _victim(vm)
    vm.sh('rm -r /root/.trash')
    vm.out('mkdir -p /root/trashme; echo x > /root/trashme/item.txt')
    plant(vm, '/root', {'.trash': '/root/victim'})
    w = vm.launch('explorer /root/trashme', 'Files')
    vm.click_text('item.txt', w)
    vm.key('delete')
    check(vm.wait_text('This drive has no Trash.', w), "the linked Trash was not refused")
    vm.key('esc')
    _unchanged(vm, before, "moving a file to a linked Trash")
    vm.out('cat /root/trashme/item.txt')


test_trash.timeout = 90
