"""Files: the usual folders of the home folder under Places, in their order, each only when it is there; they open,
take a drag and open in a tab like the other places, and the Open window lists them too."""
from c3test import *

HOME = '/root'
NAMES = ['Documents', 'Downloads', 'Music', 'Pictures', 'Videos']
ROOT = HOME + '/places'


def _rows(vm, w):
    """The sidebar's texts from Home to Trash, from the top."""
    texts = sorted((t for t in vm.texts() if t.pid == w.pid and t.x < w.x + 136), key=lambda t: t.y)
    names = [t.s for t in texts]
    return names[names.index('Home'):names.index('Trash') + 1] if 'Home' in names and 'Trash' in names else []


def _files(vm):
    w = vm.launch('explorer %s' % ROOT, 'Files')
    vm.wait_text('Places', w, timeout=20)
    return w


def _row(vm, w, name):
    return wait_for(lambda: next((t for t in vm.texts() if t.pid == w.pid and t.s == name and t.x < w.x + 136), None),
                    15, what='the row %r' % name)


def _setup(vm, names):
    vm.close_all_windows()
    vm.sh('cd %s; rm -rf %s places .appdata/files .trash; mkdir -p places %s; printf hi > places/a.txt'
          % (HOME, ' '.join(NAMES), ' '.join(names)), ok=True)


def test_every_folder_has_its_row(vm):
    _setup(vm, NAMES)
    w = _files(vm)
    check_eq(_rows(vm, w), ['Home'] + NAMES + ['Trash'], 'the places')
    vm.screendump('places')
    vm.sh('settings set ui.dark 1', ok=True)
    wait_for(lambda: vm.find_text('Videos', w) is not None, 10, what='the window in the dark look')
    vm.screendump('places-dark')
    vm.sh('settings set ui.dark 0', ok=True)
    for name in ('Music', 'Videos'):
        vm.click(*_row(vm, w, name).center)
        vm.wait_text('%s/%s' % (HOME, name), w, timeout=15)


def test_a_folder_that_is_not_there_has_no_row(vm):
    _setup(vm, ['Documents', 'Videos'])
    w = _files(vm)
    check_eq(_rows(vm, w), ['Home', 'Documents', 'Videos', 'Trash'], 'the places')


def test_a_row_takes_a_drag_and_opens_in_a_tab(vm):
    _setup(vm, NAMES)
    w = _files(vm)
    x, y = vm.wait_text('a.txt', w).center
    to = _row(vm, w, 'Music').center
    vm.drag(x, y, *to)
    wait_for(lambda: vm.sh('test -e %s/Music/a.txt && echo yes || echo no' % HOME)[1].strip().endswith('yes'), 15,
             what='the file in Music')
    vm.click(*_row(vm, w, 'Pictures').center, button='middle')
    wait_for(lambda: len([t for t in vm.texts() if t.pid == w.pid and t.s == 'Pictures']) == 2, 15,
             what='a tab of Pictures beside its row')


def test_the_open_window_has_the_same_places(vm):
    _setup(vm, NAMES)
    ed = vm.launch('editor', 'Editor')
    vm.key('ctrl', 'o')
    box = vm.wait_window('Open', timeout=20)
    vm.wait_text('Videos', box, timeout=20)
    names = [t.s for t in sorted((t for t in vm.texts() if t.pid == box.pid and t.x < box.x + 136), key=lambda t: t.y)]
    check_eq([n for n in names if n in NAMES], NAMES, 'the places of the Open window')
    vm.screendump('places-open')
    vm.key('esc')
