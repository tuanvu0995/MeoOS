"""Contacts and the system hand-off (docs/apps/contacts.md, docs/apps/handoff.md): cards that arrive from another app, and
"Write email", which hands a message to a mail app.

The sender of cards is the test app `sample` (a system app; only an image built with TESTS=1 has it). The mail app is
a stand-in made here from the handoff-pkg sample: id meo-mail, takes `add message/rfc822`, writes what it took to its
log. Pictures go to C3_SHOTS if it is set."""
import os
import shutil
import subprocess
import time

from c3test import *
from c3test.links import plant

BOOT = False                    # the setup boots the machine itself, after building the package

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PEOPLE = [('Ada', 'Byrne', 'ada@example.com'), ('Bianca', 'Moreau', 'bianca@example.com'),
          ('Dana', 'Whitfield', '')]


def home(vm):
    # the apps are started from the console, which is root's, whoever is signed in on the desktop
    return '/root'


def store(vm):
    return home(vm) + '/.appdata/contacts'


def stored(vm, text):
    return int(vm.out("cat %s/*.vcf | grep -c '%s' || true" % (store(vm), text)).strip() or 0)


def mail_log(vm):
    return vm.sh('cat %s/.appdata/meo-mail/log' % home(vm))[1]


def shot(vm, name):
    out = os.environ.get('C3_SHOTS')
    for theme, dark in (('light', 0), ('dark', 1)):
        vm.sh('settings set ui.dark %d' % dark)
        time.sleep(2)
        img = vm.screendump()
        if out:
            os.makedirs(out, exist_ok=True)
            img.save_png(os.path.join(out, '%s-%s.png' % (name, theme)))
    vm.sh('settings set ui.dark 0')
    time.sleep(2)


def begin(vm):
    """Every test starts alone: no window, Ada Byrne the only contact, Contacts started and shown."""
    vm.close_all_windows()
    ada(vm)
    return start_contacts(vm)


def row(vm, w):
    """The list row of Ada Byrne: she is selected, so her name is also the heading above the detail, higher up."""
    vm.wait_text('Ada Byrne', w, nth=1)
    return vm.find_text('Ada Byrne', w, nth=1)


def start_contacts(vm):
    w = vm.launch('contacts', 'Contacts')
    vm.wait_text('Search', w, timeout=20)
    return w


def sender(vm, button):
    """Click a button of `sample` (a system app: no sheet where one app takes the item)."""
    s = vm.window(title='Sample')
    if s is None:
        s = vm.launch('sample', 'Sample')
        # Contacts is brought forward by every hand-off and is larger: put the sender where it stays reachable,
        # below it (its three buttons stay left of the dock)
        vm.drag(s.x + 210, s.y + 12, s.x + 48, s.y + 295)
        time.sleep(.5)
        s = vm.window(title='Sample')
    vm.click_text(button, s, timeout=15)
    # the window title says what the hand-off call answered
    said = button.lower().replace(' ', '-') + ' Ok(())'
    wait_for(lambda: vm.has_text(said, vm.window(title='Sample'), exact=False), 5, what="the send of %r to be accepted" % button)


def quit_contacts(vm):
    vm.sh('killall contacts')
    wait_for(lambda: vm.window('Contacts') is None, 8, what="Contacts to end")


def test_setup(vm):
    # the stand-in mail app (`meo-` ids take a vendor key): a copy of the hand-off test package under another id
    build = os.path.dirname(os.path.abspath(vm.kernel))
    stub = os.path.join(ROOT, 'rust', 'pkg-samples', 'meo-mail')
    # a folder that is already there is not ours: stop instead of deleting it
    check(not os.path.exists(stub), "%s exists: it is not made by this test, remove it by hand" % stub)
    try:
        shutil.copytree(os.path.join(ROOT, 'rust', 'pkg-samples', 'handoff-pkg'), stub,
                        ignore=shutil.ignore_patterns('target'))
        conf = os.path.join(stub, 'package.conf')
        with open(conf) as f:
            text = f.read()
        text = (text.replace('id = handoff-pkg', 'id = meo-mail').replace('name = Handoff Test', 'name = Mail Stand-in')
                .replace('accepts = open text/x-handoff, add text/x-handoff', 'accepts = add message/rfc822'))
        with open(conf, 'w') as f:
            f.write(text)
        cargo = os.path.join(stub, 'Cargo.toml')
        with open(cargo) as f:
            text = f.read().replace('handoff-pkg', 'meo-mail')
        with open(cargo, 'w') as f:
            f.write(text)
        src = os.path.join(stub, 'src', 'main.rs')
        with open(src) as f:
            text = f.read()
        text = text.replace('"Handoff Test"', '"Mail Stand-in"').replace('const TYPE: &str = "text/x-handoff";',
                                                                         'const TYPE: &str = "message/rfc822";')
        with open(src, 'w') as f:
            f.write(text)
        r = subprocess.run(['make', 'SOC=' + vm.arch.SOC, 'BUILD=' + build, 'TEST=1', 'PKG_KEY=' + os.path.join(build, 'keys', 'pkg-test-vendor.key'), 'pkg',
                            'APP=meo-mail'], cwd=ROOT,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    finally:
        shutil.rmtree(stub, ignore_errors=True)
    check(r.returncode == 0, "the package did not build:\n%s" % r.stdout[-3000:])
    with open(os.path.join(build, 'pkgs', 'meo-mail.c3pkg'), 'rb') as f:
        package = f.read()
    vm.boot(fresh_disk=True, timeout=90)
    plant(vm, '/data/inbox', {}, files={'m.c3pkg': package})
    vm.sign_in()
    vm.out('pkg install /data/inbox/m.c3pkg', 40)
    if vm.sh('which sample')[0] != 0:
        raise AssertionError("the test app `sample` is not in this image: build it with TESTS=1 or TEST_IMAGE=1 "
                   "(tests/run.sh alone does not), then run with C3_SKIP_BUILD=1")
    vm.out('rm -rf %s' % store(vm))


test_setup.timeout = 900


def ada(vm):
    vm.out('rm -rf %s; mkdir -p %s' % (store(vm), store(vm)))
    vm.out("printf 'BEGIN:VCARD\\r\\nVERSION:4.0\\r\\nFN:Ada Byrne\\r\\nN:Byrne;Ada;;;\\r\\nEMAIL;TYPE=work:ada@example.com"
          "\\r\\nEND:VCARD\\r\\n' > %s/ada.vcf" % store(vm))


def test_one_card_fills_the_form_and_is_saved_only_by_save(vm):
    w = begin(vm)
    sender(vm, 'Add card')
    vm.wait_text('sam@example.com', w, timeout=10)
    vm.wait_text('Save', w)
    time.sleep(.5)
    check_eq(stored(vm, 'FN:Sam Carter'), 0, "stored before Save")
    shot(vm, 'contacts-handoff-form')
    vm.click_text('Save', w)
    wait_for(lambda: stored(vm, 'FN:Sam Carter') == 1, 8, what="the card to be stored by Save")


def test_several_cards_and_open_ask_first(vm):
    w = begin(vm)
    sender(vm, 'Add cards')
    vm.wait_text('Import 2 contacts?', w, timeout=10)
    shot(vm, 'contacts-handoff-import')
    vm.click_text('Cancel', w, nth=-1)
    time.sleep(.5)
    check_eq(stored(vm, 'FN:Ira Novak'), 0, "stored although cancelled")
    sender(vm, 'Open card')
    vm.wait_text('Import 1 contact?', w, timeout=10)
    vm.click_text('Cancel', w, nth=-1)


def test_unsaved_edits_are_asked_about(vm):
    w = begin(vm)
    vm.click_text('Ada Byrne', w)
    vm.click_text('Edit', w)
    vm.wait_text('Save', w)
    vm.type('x')
    sender(vm, 'Add cards')
    vm.wait_text('Discard changes?', w, timeout=10)
    shot(vm, 'contacts-discard-received')
    vm.click_text('Cancel', w, nth=-1)                  # keeps the form, drops the item
    time.sleep(.5)
    check(vm.find_text('Import 2 contacts?', w) is None, "the dropped item came back")
    sender(vm, 'Add cards')
    vm.wait_text('Discard changes?', w, timeout=10)
    vm.click_text('Discard', w, nth=-1)
    vm.wait_text('Import 2 contacts?', w, timeout=10)
    vm.click_text('Import', w, nth=-1)
    wait_for(lambda: stored(vm, 'FN:Ira Novak') == 1, 10, what="the import")
    check_eq(stored(vm, 'FN:Sam Carter'), 1, "the other card of the import")


def test_a_second_item_waits_while_a_question_is_open(vm):
    w = begin(vm)
    sender(vm, 'Open card')
    vm.wait_text('Import 1 contact?', w, timeout=10)
    sender(vm, 'Add card')
    time.sleep(1)
    check(vm.find_text('Import 1 contact?', w) is not None, "the question went away")
    vm.click_text('Cancel', w, nth=-1)
    vm.wait_text('Save', w, timeout=10)                 # the second item arrives after the first is answered
    vm.click_text('Cancel', w, nth=-1)


def test_write_email_hands_a_message_to_mail(vm):
    w = begin(vm)
    mail = vm.wait_text('ada@example.com', w)
    shot(vm, 'contacts-envelope')
    vm.click(mail.x + mail.w + 16, mail.y + mail.h // 2)         # the envelope after the address
    wait_for(lambda: 'took add message/rfc822 from contacts' in mail_log(vm), 15, what="the mail app's log")
    check('To: Ada Byrne <ada@example.com>' in mail_log(vm), mail_log(vm))
    # the row menu does the same
    before = mail_log(vm).count('took add')
    vm.click(*row(vm, w).center, button='right')
    vm.click_text('Write email')
    wait_for(lambda: mail_log(vm).count('took add') == before + 1, 15, what="the second message")
    vm.close_all_windows()


def test_write_email_without_a_mail_app_says_so(vm):
    vm.out('pkg remove meo-mail')
    w = begin(vm)
    vm.click(*row(vm, w).center, button='right')
    vm.click_text('Write email')
    vm.wait_text('There is no mail app to write with.', w, timeout=10)
    shot(vm, 'contacts-no-mail')
    vm.click_text('OK', w)
    quit_contacts(vm)
    vm.out('rm -rf %s' % store(vm))


def test_cards_with_no_contact_or_damaged(vm):
    w = begin(vm)
    sender(vm, 'Empty card')
    vm.wait_text('No contacts in this card.', w, timeout=10)
    shot(vm, 'contacts-no-contacts-card')
    vm.click_text('OK', w, nth=-1)
    sender(vm, 'Broken card')
    time.sleep(1.5)
    shot(vm, 'contacts-broken-card')
    vm.key('esc')
    time.sleep(.5)


def test_a_long_address_keeps_its_button_and_a_bad_one_has_none(vm):
    vm.close_all_windows()
    ada(vm)
    card = ("printf 'BEGIN:VCARD\\r\\nVERSION:4.0\\r\\nFN:%s\\r\\nN:%s;%s;;;\\r\\n%s\\r\\nEND:VCARD\\r\\n' > %s/%s.vcf")
    full = ('EMAIL;TYPE=work:%s\\r\\nEMAIL;TYPE=home:%s\\r\\nTEL;TYPE=cell:+84 90 123 4567\\r\\n'
            'ADR:;;12 Ly Tu Trong;Da Nang;;;\\r\\nBDAY:19940503\\r\\nNOTE:Met at the meetup')
    vm.out(card % ('Cora Long', 'Long', 'Cora', 'EMAIL;TYPE=work:a.very.long.address.to.test.the.layout.of.the.detail.pane@subdomain.example.com',
                   store(vm), 'cora'))
    vm.out(card % ('Ben Odd', 'Odd', 'Ben', 'EMAIL;TYPE=work:ben@example.com\\\\,evil@example.org', store(vm), 'ben'))
    vm.out(card % ('Dana Full', 'Full', 'Dana', full % ('dana.full@example.org', 'dana@example.net'), store(vm), 'dana'))
    vm.out(card % ('Eli Full', 'Full', 'Eli', full % ('eli.full@example.org', 'eli bad'), store(vm), 'eli'))
    vm.out(card % ('Zed Empty', 'Empty', 'Zed', 'NOTE:no address', store(vm), 'zed'))
    vm.out(card % ('Fay Mixed', 'Mixed', 'Fay', 'EMAIL;TYPE=work:fay bad\\r\\nEMAIL;TYPE=home:fay@example.org', store(vm), 'fay'))
    w = start_contacts(vm)
    vm.click_text('Cora Long', w)
    time.sleep(1)
    shot(vm, 'contacts-long-address')
    vm.click_text('Dana Full', w)
    time.sleep(1)
    shot(vm, 'contacts-full-with-button')
    vm.click_text('Eli Full', w)
    time.sleep(1)
    shot(vm, 'contacts-full-bad-address')
    vm.click(*vm.find_text('Zed Empty', w, nth=0).center, button='right')
    vm.wait_text('Write email', w)
    shot(vm, 'contacts-row-menu-disabled')
    vm.key('esc')
    # a contact with only a note: one line under the head
    vm.click_text('Zed Empty', w)
    time.sleep(1)
    shot(vm, 'contacts-note-only')
    # a bad address only: no envelope, "Write email" disabled
    vm.click_text('Ben Odd', w)
    time.sleep(1)
    shot(vm, 'contacts-bad-address')
    vm.click(*vm.find_text('Ben Odd', w, nth=1).center, button='right')
    vm.wait_text('Write email', w)
    shot(vm, 'contacts-row-menu-bad-address')
    vm.click_text('Write email')
    time.sleep(1)
    check(vm.find_text('This is not an address to write to.', w) is None and vm.find_text('There is no mail app', w) is None,
          "a disabled item did something")
    vm.key('esc')
    # a bad address first, then a good one: the good one is offered (no mail app is left here: that is the answer)
    vm.click(*vm.find_text('Fay Mixed', w, nth=0).center, button='right')
    vm.wait_text('Write email', w)
    vm.click_text('Write email')
    vm.wait_text('There is no mail app to write with.', w, timeout=10)
    vm.click_text('OK', w)
    quit_contacts(vm)
    vm.out('rm -rf %s' % store(vm))

# ten pictures, each in two themes
test_a_long_address_keeps_its_button_and_a_bad_one_has_none.timeout = 240
