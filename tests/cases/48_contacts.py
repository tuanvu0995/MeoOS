"""Contacts: the empty window, a new contact, import, search, the Edit menu by mouse, delete, export."""
import time
from c3test import *

STORE = '/root/.appdata/contacts'
SOURCE = '/root/people.vcf'
# made-up people: first name, last name, company, further lines of the card
PEOPLE = [
    ('Ada', 'Byrne', 'Harbor Studio', ('EMAIL;TYPE=work:ada@example.com', 'EMAIL;TYPE=home:ada.byrne@example.org',
                                       'TEL;TYPE=cell:+1 555 0100', 'TEL;TYPE=work:+1 555 0101',
                                       'ADR:;;12 Orchard Lane, Springfield;;;;', 'BDAY:1991-04-12',
                                       'NOTE:Prefers a call in the morning.')),
    ('Adrian', 'Cole', '', ('TEL;TYPE=cell:+1 555 0102',)),
    ('Bianca', 'Moreau', 'Northwind Books', ('EMAIL;TYPE=work:bianca@example.com',)),
    ('Bruno', 'Keller', '', ('TEL;TYPE=home:+1 555 0103',)),
    ('Carlos', 'Vega', 'Vega Cycles', ('EMAIL;TYPE=work:carlos@example.com', 'TEL;TYPE=work:+1 555 0177')),
    ('Clara', 'Nguyen', '', ('EMAIL;TYPE=home:clara@example.org',)),
    ('Dana', 'Whitfield', '', ('TEL;TYPE=cell:+1 555 0104',)),
    ('Elif', 'Demir', 'Lantern Cafe', ('EMAIL;TYPE=work:elif@example.com',)),
    ('Jonas', 'Berg', '', ('TEL;TYPE=cell:+1 555 0105',)),
    ('Mira', 'Okafor', '', ('EMAIL;TYPE=home:mira@example.org',)),
    ('Sam', 'Ortiz', '', ('TEL;TYPE=cell:+1 555 0106',)),
]


def quit_app(vm):
    vm.sh('killall contacts')
    wait_for(lambda: vm.window('Contacts') is None, 8, what="Contacts to end")


def clean(vm):
    if vm.window('Contacts'):
        quit_app(vm)
    vm.sh('rm -rf %s %s /root/contacts.vcf' % (STORE, SOURCE), ok=True)


def write_source(vm):
    for first, last, company, more in PEOPLE:
        lines = ['BEGIN:VCARD', 'VERSION:4.0', 'FN:%s %s' % (first, last), 'N:%s;%s;;;' % (last, first)]
        lines += ['ORG:%s' % company] if company else []
        for line in lines + list(more) + ['END:VCARD']:
            vm.sh("echo '%s' >> %s" % (line, SOURCE), ok=True)


def start(vm, *args):
    w = vm.launch(' '.join(('contacts',) + args), 'Contacts')
    vm.wait_text('Search', w, timeout=20)
    return w


def with_people(vm):
    """The app with the sample contacts imported, the first one selected on the next start."""
    clean(vm)
    write_source(vm)
    w = start(vm, SOURCE)
    vm.wait_text('Import %d contacts?' % len(PEOPLE), w, timeout=10)
    vm.click_text('Import', w, nth=-1)
    vm.wait_text('%d contacts' % len(PEOPLE), w, timeout=20)
    quit_app(vm)
    return start(vm)


def stored(vm, text):
    """How many contact files hold `text`."""
    return int(vm.out("cat %s/*.vcf | grep -c '%s' || true" % (STORE, text)).strip() or 0)


def menu(vm, title, item):
    vm.click_text(title)
    time.sleep(.3)
    vm.click_text(item)
    time.sleep(.3)


def test_empty_window_and_new_contact(vm):
    clean(vm)
    w = start(vm)
    vm.wait_text('No contacts', w)
    vm.wait_text('0 contacts', w)
    vm.click_text('New contact', w)
    vm.wait_text('First name', w)
    vm.type('Nora')
    vm.click_text('Last name', w)
    vm.type('Quinn')
    vm.click_text('+ Add field', w)
    vm.click_text('Email')
    vm.click_text('Email', w)
    vm.type('nora@example.com')
    vm.click_text('Save', w)
    vm.wait_text('1 contact', w, timeout=10)
    check_eq(stored(vm, 'FN:Nora Quinn'), 1)
    check_eq(stored(vm, 'nora@example.com'), 1)
    clean(vm)


def test_import_and_search(vm):
    w = with_people(vm)
    vm.wait_text('%d contacts' % len(PEOPLE), w)
    vm.click_text('Search', w)
    vm.type('vega')
    vm.wait_text('1 found', w)
    vm.wait_text('carlos@example.com', w)   # the only result is selected
    vm.key('ctrl', 'a')
    vm.type('5550104')                  # a phone number, typed without its spaces
    vm.wait_text('1 found', w)
    vm.wait_text('Dana Whitfield', w)
    vm.key('esc')
    vm.wait_text('%d contacts' % len(PEOPLE), w)
    clean(vm)


def test_edit_menu_by_mouse(vm):
    w = with_people(vm)
    menu(vm, 'Edit', 'Edit contact')
    vm.wait_text('Save', w)
    # the first name has the keyboard
    menu(vm, 'Edit', 'Select all')
    menu(vm, 'Edit', 'Copy')
    vm.click_text('Byrne', w)
    menu(vm, 'Edit', 'Select all')
    menu(vm, 'Edit', 'Paste')
    check(vm.find_text('Byrne', w) is None, "Paste did not replace the last name")
    menu(vm, 'Edit', 'Undo')
    vm.wait_text('Byrne', w)
    menu(vm, 'Edit', 'Redo')
    wait_for(lambda: vm.find_text('Byrne', w) is None, 6, what="Redo")
    menu(vm, 'Edit', 'Select all')
    menu(vm, 'Edit', 'Cut')
    vm.wait_text('Last name', w)        # the hint of an empty field
    menu(vm, 'Edit', 'Paste')
    vm.click_text('Save', w)
    vm.wait_text('%d contacts' % len(PEOPLE), w, timeout=10)
    check_eq(stored(vm, 'FN:Ada Ada'), 1)
    clean(vm)


def test_discard_and_delete_ask_first(vm):
    w = with_people(vm)
    menu(vm, 'Edit', 'Edit contact')
    vm.wait_text('Save', w)
    vm.type('x')
    vm.click_text('Adrian Cole', w)
    vm.wait_text('Discard changes?', w)
    vm.click_text('Discard', w, nth=-1)
    vm.wait_text('+1 555 0102', w)
    check_eq(stored(vm, 'FN:Ada Byrne'), 1)
    vm.key('delete')
    vm.wait_text('Delete Adrian Cole?', w)
    vm.key('ret')                       # Enter does not delete
    time.sleep(.5)
    check_eq(stored(vm, 'FN:Adrian Cole'), 1)
    if vm.find_text('Delete Adrian Cole?', w):
        vm.click_text('Cancel', w)
    menu(vm, 'File', 'Delete contact')
    vm.wait_text('Delete Adrian Cole?', w)
    vm.click_text('Delete', w, nth=-1)
    vm.wait_text('%d contacts' % (len(PEOPLE) - 1), w, timeout=10)
    check_eq(stored(vm, 'FN:Adrian Cole'), 0)
    clean(vm)


def test_row_menu_and_export(vm):
    w = with_people(vm)
    vm.click(*vm.wait_text('Bianca Moreau', w).center, button='right')
    vm.click_text('Copy email')
    menu(vm, 'Edit', 'Find')
    vm.key('ctrl', 'v')
    vm.wait_text('1 found', w)
    vm.wait_text('bianca@example.com', w)
    vm.key('esc')
    menu(vm, 'File', 'Export all...')
    time.sleep(1.5)
    vm.key('ret')
    wait_for(lambda: vm.sh('test -f /root/contacts.vcf')[0] == 0, 10, what="the exported file")
    check_eq(int(vm.out('grep -c BEGIN:VCARD /root/contacts.vcf').strip()), len(PEOPLE))
    clean(vm)
