"""Files: the search box also looks in the folders below; what is done with a match is done where it is."""
import time
from c3test import *

ROOT = '/root/find'


def _fresh(vm, *paths):
    """A tree of its own for one test: paths ending in '/' are folders, the others files holding their path."""
    vm.sh('rm -rf %s /root/.appdata/files /root/.trash; mkdir -p %s' % (ROOT, ROOT), ok=True)
    for path in paths:
        folder = path if path.endswith('/') else path.rpartition('/')[0]
        if folder:
            vm.sh('mkdir -p %s/%s' % (ROOT, folder), ok=True)
        if not path.endswith('/'):
            vm.sh('printf %s > %s/%s' % (path, ROOT, path), ok=True)


def _files(vm):
    w = vm.launch('explorer %s' % ROOT, 'Files')
    vm.wait_text('Places', w, timeout=20)
    return w


def _close(vm, w):
    vm.close_window(w)
    wait_for(lambda: vm.ended(w.pid), 5, what="the window's task to end")


def _is(vm, path, yes, what):
    want = 'yes' if yes else 'no'
    wait_for(lambda: vm.sh('test -e "%s" && echo yes || echo no' % path)[1].strip().endswith(want), 8, what=what)


def _search(vm, w, text):
    vm.click_text('Search', w)
    time.sleep(.3)
    vm.type(text)


def _done(vm, w, count):
    vm.wait_text('%d found' % count, w, exact=False, timeout=15)
    wait_for(lambda: vm.find_text('searching...', w, exact=False) is None, 15, what="the search to end")


def _gone(vm, w, label):
    wait_for(lambda: vm.find_text(label, w) is None, 8, what="'%s' to leave the list" % label)


def test_matches_below_the_folder_with_their_folders(vm):
    _fresh(vm, 'note.txt', 'other.txt', 'docs/deep/Nöte-old.txt', 'docs/plan.txt')
    w = _files(vm)
    _search(vm, w, 'note')
    _done(vm, w, 2)
    vm.wait_text('docs/deep', w, timeout=8)
    top = vm.wait_text('note.txt', w).center[1]
    check(vm.wait_text('docs/deep', w).center[1] > top, "matches are in the list's order: note before Nöte")
    check(vm.find_text('other.txt', w) is None, "what does not match is listed")
    check(vm.find_text('plan.txt', w) is None, "what does not match is listed")
    _close(vm, w)


def test_two_of_one_name_are_told_apart_by_the_trash_and_undo(vm):
    _fresh(vm, 'a/same.txt', 'b/same.txt')
    w = _files(vm)
    _search(vm, w, 'same')
    _done(vm, w, 2)
    vm.click(*vm.wait_text('b', w).center)
    vm.wait_text('1 selected', w, exact=False, timeout=8)
    vm.key('delete')
    _is(vm, ROOT + '/b/same.txt', False, "the one of b in the Trash")
    _is(vm, ROOT + '/a/same.txt', True, "the one of a untouched")
    _gone(vm, w, 'b')
    vm.wait_text('a', w, timeout=8)
    vm.key('ctrl', 'z')
    _is(vm, ROOT + '/b/same.txt', True, "it is back")
    check_eq(vm.out('cat %s/b/same.txt' % ROOT), 'b/same.txt')
    vm.wait_text('b', w, timeout=8)
    vm.wait_text('a', w, timeout=8)
    _close(vm, w)


def test_rename_and_drag_of_a_match(vm):
    _fresh(vm, 'sub/in/draft-x.txt', 'sub/draft-y.txt')
    vm.sh('rm -f /root/draft-y.txt', ok=True)
    w = _files(vm)
    _search(vm, w, 'draft')
    _done(vm, w, 2)
    vm.click(*vm.wait_text('draft-x.txt', w).center)
    vm.key('f2')
    time.sleep(.6)
    vm.key('ctrl', 'a')
    vm.type('draft-z.txt\n')
    _is(vm, ROOT + '/sub/in/draft-z.txt', True, "renamed where it is")
    _is(vm, ROOT + '/draft-z.txt', False, "not moved to the open folder")
    vm.wait_text('draft-z.txt', w, timeout=8)
    vm.wait_text('sub/in', w, timeout=8)
    sx, sy = vm.wait_text('draft-y.txt', w).center
    time.sleep(.3)
    vm.drag(sx, sy, *vm.wait_text('Home', w).center, steps=12)
    _is(vm, '/root/draft-y.txt', True, "dragged to Home")
    _gone(vm, w, 'draft-y.txt')
    vm.wait_text('draft-z.txt', w, timeout=8)
    vm.sh('rm -f /root/draft-y.txt', ok=True)
    _close(vm, w)


def test_escape_brings_the_folder_back_and_show_in_folder(vm):
    _fresh(vm, 'aaa.txt', 'keep.txt', 'far/away/target.txt')
    w = _files(vm)
    vm.click(*vm.wait_text('keep.txt', w).center)
    vm.wait_text('1 selected', w, exact=False, timeout=8)
    _search(vm, w, 'targ')
    _done(vm, w, 1)
    vm.key('esc')
    vm.wait_text('aaa.txt', w, timeout=8)
    vm.wait_text('3 items, 1 selected', w, exact=False, timeout=8)
    _search(vm, w, 'targ')
    _done(vm, w, 1)
    vm.click(*vm.wait_text('target.txt', w).center, button='right')
    vm.click_text('Show in folder')
    vm.wait_text('1 item, 1 selected', w, exact=False, timeout=8)
    vm.wait_text('target.txt', w, timeout=8)
    _close(vm, w)


def test_hidden_files_are_searched_only_while_shown(vm):
    _fresh(vm, 'plain/seen.cfg', '.secret/unseen.cfg')
    w = _files(vm)
    _search(vm, w, 'cfg')
    _done(vm, w, 1)
    vm.key('ctrl', 'h')
    _done(vm, w, 2)
    vm.wait_text('.secret', w, timeout=8)
    vm.key('ctrl', 'h')
    _done(vm, w, 1)
    _close(vm, w)


def test_a_search_without_a_match_says_so(vm):
    _fresh(vm, 'a/one.txt')
    w = _files(vm)
    _search(vm, w, 'zzz')
    vm.wait_text('Nothing found', w, timeout=15)
    vm.wait_text('0 found', w, exact=False, timeout=8)
    _close(vm, w)
