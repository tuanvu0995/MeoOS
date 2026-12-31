"""The desktop's window is the whole screen: the picture goes under the top bar, everything else stays below it."""
import time

from c3test import *


def _setup(vm):
    time.sleep(3)
    vm.sign_in()
    home = '/home/' + vm.desktop_user                 # the desktop does not run as root
    vm.sh('rm -rf {0}/Desktop {0}/.desktop-positions; mkdir -p {0}/Desktop; printf x > {0}/Desktop/a.txt'.format(home), ok=True)
    vm.sh('chown -R %s %s' % (vm.desktop_user, home), ok=True)
    # the harness signs in without what a session starts; the desktop is one of those, so sign in again
    vm.sh('session logout', ok=True)
    time.sleep(2)
    vm.sh('session login %s' % vm.desktop_user, ok=True)
    vm.wait_text('a.txt', timeout=30)
    time.sleep(1)


def test_the_desktop_covers_the_screen_and_keeps_below_the_bar(vm):
    _setup(vm)
    d = vm.window(title='Desktop')
    wins, info = vm.wininfo()
    bar = info['bar']
    check_eq((d.x, d.y, d.w, d.h), (0, 0, vm.screen[0], vm.screen[1]), "the desktop's window")
    # the icons stand where they stood: the first one's tile starts 4 px below the bar
    trash = vm.wait_text('Trash', d)
    check(bar + 30 <= trash.y <= bar + 60, "Trash is not where it was: %s" % trash.y)
    # the pointer on the bar never reaches the desktop: a right click there opens no menu of the desktop
    vm.click(400, bar // 2, button='right')
    time.sleep(.5)
    check(vm.find_text('Change wallpaper...') is None, "a click on the bar reached the desktop")
    # a menu at the top of the desktop stays below the bar
    vm.click(400, bar + 2, button='right')
    item = vm.wait_text('View', vm.window(title='Desktop'))
    check(item.y >= bar, "the menu lies under the bar")
    vm.key('esc')
    time.sleep(.5)
    # a rubber band taken into the bar still selects, and the icon can be dragged to the top: it stays below
    vm.drag(200, 200, 10, 2)
    vm.key('f2')
    time.sleep(.4)
    vm.key('esc')
    a = vm.wait_text('a.txt', vm.window(title='Desktop'))
    vm.drag(a.center[0], a.center[1], 500, 2, steps=10)
    time.sleep(.8)
    a = vm.wait_text('a.txt', vm.window(title='Desktop'))
    check(a.y >= bar, "an icon went under the bar: %s" % a.y)
    for theme, dark in (('dark', 1), ('light', 0)):
        vm.out('settings set ui.dark %d' % dark)
        time.sleep(2)
        vm.screendump('desktop-underbar-%s' % theme)


test_the_desktop_covers_the_screen_and_keeps_below_the_bar.timeout = 120
