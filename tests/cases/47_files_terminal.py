"""Files: Open in Terminal starts a shell in the folder, whatever its name holds."""
import time
from c3test import *

ROOT = '/root/term'
NAME = "it's here"


def test_open_in_terminal_of_a_folder_with_a_space_and_a_quote(vm):
    vm.sh('rm -rf %s; mkdir -p "%s/%s"' % (ROOT, ROOT, NAME), ok=True)
    vm.sh('rm -f /root/term-pwd', ok=True)
    w = vm.launch('explorer %s' % ROOT, 'Files')
    vm.click(*vm.wait_text(NAME, w, timeout=20).center, button='right')
    vm.click_text('Open in Terminal')
    t = wait_for(lambda: vm.window('Terminal'), 10, what="the Terminal")
    time.sleep(.8)
    vm.type('pwd > /root/term-pwd\n')
    wait_for(lambda: vm.sh('cat /root/term-pwd')[1].strip().endswith(NAME), 10, what="the folder the shell is in")
    check_eq(vm.out('cat /root/term-pwd').strip(), '%s/%s' % (ROOT, NAME))
    vm.sh('killall terminal', ok=True)
    vm.close_window(w)
