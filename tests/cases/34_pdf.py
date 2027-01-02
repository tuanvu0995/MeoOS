"""The PDF viewer (the program pdf with its helper pdfrender): a document drawn page by page, the page and zoom
controls, a file that is not a document, the small window without a file, and the Print dialog with the file it
writes, with a password; printing a note as text, and what happens to the dialog when the system speaks to its window. Screenshots are kept in the output folder."""
import struct
import time

from c3test import *

HOME = '/home/tester'
DOCS = HOME + '/Documents'
# three A4 pages of text in a font the file does not carry, with a red square; no cross-reference table, which
# the renderer rebuilds
LINES = ['%PDF-1.7',
         '1 0 obj <</Type/Catalog/Pages 2 0 R>> endobj',
         '2 0 obj <</Type/Pages/Kids[5 0 R 6 0 R 7 0 R]/Count 3>> endobj',
         '3 0 obj <</Length 90>>stream',
         'BT /F1 28 Tf 60 760 Td (A page of the test document) Tj ET 1 0 0 rg 60 600 120 90 re f',
         'endstream endobj',
         '4 0 obj <</Type/Font/Subtype/Type1/BaseFont/Times-Roman>> endobj',
         '5 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 595 842]/Contents 3 0 R',
         '/Resources<</Font<</F1 4 0 R>>>>>> endobj',
         '6 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 595 842]/Contents 3 0 R',
         '/Resources<</Font<</F1 4 0 R>>>>>> endobj',
         '7 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 595 842]/Contents 3 0 R',
         '/Resources<</Font<</F1 4 0 R>>>>>> endobj',
         'trailer <</Root 1 0 R>>']


def _need_renderer(vm):
    if vm.arch.SOC == 'qemu-pc':
        raise Skip("no PDF renderer on amd64 yet (docs/apps/pdf.md)")


def _setup(vm):
    time.sleep(3)
    vm.sign_in()
    vm.sh('mkdir -p %s; echo not a document > %s/broken.pdf' % (DOCS, DOCS))
    vm.sh('echo > %s/three.pdf' % DOCS)
    for line in LINES:
        vm.sh("echo '%s' >> %s/three.pdf" % (line, DOCS))
    vm.sh('chown -R %s %s' % (vm.desktop_user, HOME))


def test_a_document_is_shown(vm):
    _setup(vm)
    _need_renderer(vm)
    w = vm.launch('pdf %s/three.pdf' % DOCS, 'three.pdf', timeout=60)
    vm.wait_text('of 3', w, timeout=60)
    vm.wait_text('A4, 210 x 297 mm', w, timeout=15)
    check('pdfrender' in vm.out('ps'), "the renderer is not a process of its own")
    time.sleep(8)                                                # the squares of the first view
    shot = vm.screendump('pdf-document')
    check(shot is not None, "no picture")


def test_pages_and_zoom(vm):
    _need_renderer(vm)
    w = vm.window('three.pdf')
    vm.click(*w.grip)
    vm.key('pgdn')
    vm.key('pgdn')
    vm.key('end')
    time.sleep(6)
    vm.screendump('pdf-last-page')
    vm.key('home')
    vm.type('+')
    time.sleep(6)
    vm.screendump('pdf-zoomed')
    vm.type('0')
    time.sleep(6)
    vm.screendump('pdf-fit-width')
    vm.key('ctrl', 'w')
    vm.wait_no_window('three.pdf', timeout=15)
    wait_for(lambda: 'pdfrender' not in vm.out('ps'), 15, what="the renderer to end")


PRINTED = DOCS + '/three (print).pdf'


def _print_dialog(vm):
    vm.launch('pdf %s/three.pdf' % DOCS, 'three.pdf', timeout=60)
    w = vm.wait_window('three.pdf')
    vm.wait_text('of 3', w, timeout=60)
    time.sleep(3)
    vm.click(*w.grip)
    vm.key('ctrl', 'p')
    d = vm.wait_window('Print', timeout=30)
    vm.wait_text('Save as PDF', d, timeout=30)
    vm.wait_text('1 of 3', d, timeout=30)
    return d


def _go_through_the_dialog(vm, theme):
    d = _print_dialog(vm)
    time.sleep(2)
    vm.screendump('print-default' + theme)
    vm.click_text('Range', d)
    vm.click_text('Range', d, dx=90)
    vm.type('1-2')
    vm.wait_text('1 of 2', d, timeout=15)
    vm.click_text('Header and footer', d)
    vm.click_text('Title', d)
    vm.click_text('Date', d)
    vm.click_text('Page number', d)
    time.sleep(2)
    vm.screendump('print-header-footer' + theme)
    vm.click_text('Layout', d)
    vm.click_text('4', d)
    vm.wait_text('Sheet 1 of 1', d, timeout=15)
    time.sleep(2)
    vm.screendump('print-four-per-sheet' + theme)
    # the tallest the dialog gets: a paper and margins of one's own
    vm.click_text('1', d)
    vm.click_text('PDF', d)                                   # one section at a time: no "Custom" but the paper's
    vm.click_text('A4', d)
    vm.click_text('Custom')
    vm.click_text('Layout', d)
    vm.click_text('Custom', d, nth=1)                           # the margins, under the paper
    time.sleep(2)
    vm.screendump('print-custom' + theme)
    check(vm.has_text('Save...', d) and vm.has_text('Size (mm)', d), "the tallest layout does not fit")
    vm.key('esc')
    vm.wait_no_window('Print', timeout=15)
    vm.key('ctrl', 'w')
    vm.wait_no_window('three.pdf', timeout=15)


def test_the_print_dialog(vm):
    _need_renderer(vm)
    _go_through_the_dialog(vm, '')


def test_the_dark_theme(vm):
    _need_renderer(vm)
    vm.out('settings set ui.dark 1')
    vm.launch('pdf %s/three.pdf' % DOCS, 'three.pdf', timeout=60)
    w = vm.wait_window('three.pdf')
    vm.wait_text('of 3', w, timeout=60)
    time.sleep(8)
    vm.screendump('pdf-document-dark')
    vm.click(*w.grip)
    vm.key('ctrl', 'w')
    vm.wait_no_window('three.pdf', timeout=15)
    _go_through_the_dialog(vm, '-dark')
    vm.out('settings set ui.dark 0')


def test_saving_with_a_password(vm):
    _need_renderer(vm)
    d = _print_dialog(vm)
    vm.click_text('PDF', d)
    vm.click_text('Password', d, dx=170)
    vm.type('secret')
    time.sleep(1)
    vm.screendump('print-password')
    vm.click_text('Save...', d)
    c = vm.wait_window('Save as', timeout=30)
    time.sleep(1)
    # a click on the dialog's title bar raises the group: the chooser stays on top of it
    d = vm.wait_window('Print')
    vm.click(d.x + 40, d.y + 13)
    time.sleep(1)
    order = [w.title for w in vm.windows()]
    check(order.index('Save as') > order.index('Print'), "the chooser went under the dialog: %s" % order)
    vm.screendump('print-save-as')
    vm.click(*c.grip)
    vm.key('ret')
    vm.wait_no_window('Print', timeout=90)
    check(vm.out('head -c 8 "%s"' % PRINTED).startswith('%PDF-1.7'), "no PDF file was written")
    vm.key('ctrl', 'w')
    vm.wait_no_window('three.pdf', timeout=15)


def test_the_saved_file_opens_with_its_password(vm):
    _need_renderer(vm)
    vm.launch('pdf "%s"' % PRINTED, timeout=60)
    vm.wait_text('three (print).pdf is protected', timeout=60)
    time.sleep(1)
    vm.screendump('pdf-password')
    vm.type('x')
    vm.key('ret')
    vm.wait_text('That password is not right.', timeout=60)
    vm.type('secret')
    vm.key('ret')
    w = vm.wait_window('three (print).pdf', timeout=30)
    vm.wait_text('of 3', w, timeout=60)
    time.sleep(8)
    vm.screendump('pdf-opened-again')
    vm.key('ctrl', 'w')


def test_a_damaged_file_says_so(vm):
    _need_renderer(vm)
    vm.launch('pdf %s/broken.pdf' % DOCS, timeout=60)
    vm.wait_text("Can't open broken.pdf", timeout=60)
    vm.wait_text('The file is damaged.')
    time.sleep(1)
    vm.screendump('pdf-damaged')
    vm.key('ret')
    time.sleep(1)


def test_without_a_file(vm):
    w = vm.launch('pdf', 'PDF', timeout=60)
    vm.wait_text('Open...', timeout=30)
    time.sleep(1)
    vm.screendump('pdf-empty')
    vm.click_text('Open...')
    c = vm.wait_window('Open', timeout=30)
    vm.wait_text('PDF files', c, timeout=15)
    time.sleep(.8)
    vm.screendump('pdf-chooser')
    vm.key('esc')
    vm.wait_no_window('Open', timeout=15)
    check(w is not None, "no window")


def test_files_and_all_apps_show_it(vm):
    _need_renderer(vm)
    for w in vm.windows():
        if w.title == 'PDF':
            vm.close_window(w)
            break
    vm.click(*vm.wininfo()[1]['start'])
    vm.click_text('All apps')
    vm.wait_text('PDF', timeout=15)
    time.sleep(1)
    vm.screendump('pdf-all-apps')
    vm.key('esc')
    vm.click(500, 400)
    w = vm.launch('explorer %s' % DOCS, 'Files', timeout=60)
    vm.click_text('three.pdf', w, double=True, timeout=30)
    d = vm.wait_window('three.pdf', timeout=30)
    vm.wait_text('of 3', d, timeout=60)
    time.sleep(2)
    vm.screendump('pdf-from-files')
    vm.click(*d.grip)
    vm.key('ctrl', 'w')
    vm.wait_no_window('three.pdf', timeout=15)


def test_photos_prints_its_picture(vm):
    side = 16
    pixels = b''.join(bytes((200, 80, 40)) if (x // 4 + y // 4) % 2 else bytes((40, 80, 200))
                      for y in range(side) for x in range(side))
    data = (b'BM' + struct.pack('<IHHI', 54 + len(pixels), 0, 0, 54)
            + struct.pack('<IiiHHIIiiII', 40, side, side, 1, 24, 0, len(pixels), 2835, 2835, 0, 0) + pixels)
    path = DOCS + '/squares.bmp'
    for i in range(0, len(data), 24):
        vm.out("echo -e -n '%s' >> %s" % (''.join('\\x%02x' % b for b in data[i:i + 24]), path))
    w = vm.launch('photos %s' % path, 'squares.bmp', timeout=60)
    time.sleep(3)
    vm.click(*w.grip)
    vm.key('ctrl', 'p')
    d = vm.wait_window('Print', timeout=30)
    vm.wait_text('1 of 1', d, timeout=30)
    time.sleep(2)
    vm.screendump('print-photos')
    vm.key('esc')
    vm.wait_no_window('Print', timeout=15)


# Notes started from the console's shell keeps its notes in root's home
NOTE = '/root/Notes/Printed.md'
NOTE_PDF = '/root/Documents/Printed.pdf'


def _print_a_note(vm):
    w = vm.launch('notes', 'Notes', timeout=60)
    vm.click_text('Printed note', w, timeout=30)
    time.sleep(1)
    vm.key('ctrl', 'p')
    d = vm.wait_window('Print', timeout=30)
    vm.wait_text('Save as PDF', d, timeout=30)
    time.sleep(2)
    return d


def test_a_note_prints_as_text(vm):
    vm.sh('mkdir -p /root/Notes /root/Documents')
    for line in ('Printed note', 'Tiếng Việt: được, ngỹ', 'a line that is long enough to be wrapped ' * 4):
        vm.sh("echo '%s' >> %s" % (line, NOTE))
    _need_renderer(vm)                                          # the note above serves a later test
    d = _print_a_note(vm)
    vm.screendump('print-note')
    vm.click_text('PDF', d)
    time.sleep(1)
    vm.screendump('print-note-no-password')
    vm.click_text('Save...', d)
    c = vm.wait_window('Save as', timeout=30)
    time.sleep(1)
    vm.click(*c.grip)
    vm.key('ret')
    vm.wait_no_window('Print', timeout=90)
    check(vm.out('grep -c ToUnicode "%s"' % NOTE_PDF).strip() != '0', "the file has no text")
    vm.close_window(vm.window('Notes'))
    vm.launch('pdf "%s"' % NOTE_PDF, 'Printed.pdf', timeout=60)
    w = vm.wait_window('Printed.pdf')
    vm.wait_text('of 1', w, timeout=60)
    time.sleep(6)
    vm.screendump('pdf-of-a-note')
    vm.close_window(vm.window('Printed.pdf'))


def test_the_dialog_stays_with_its_window(vm):
    d = _print_a_note(vm)
    owner = d.pid
    vm.out('settings set ui.dark 1')                             # the theme changes under the dialog
    time.sleep(3)
    vm.screendump('print-theme-changed')
    d = vm.wait_window('Print')
    vm.click(*d.minimize)

    def group():
        return [x for x in vm.windows() if x.pid == owner]

    wait_for(lambda: len(group()) == 2 and all(x.minimized for x in group()), 15,
             what="the dialog to be minimised with its window")
    ids = [x.id for x in group()]
    vm.click(*[at for i, at in vm.wininfo()[1]['chips'] if i in ids][0])      # the app's cell in the bar
    wait_for(lambda: not any(x.minimized for x in group()), 15, what="both to come back")
    d = vm.wait_window('Print', timeout=30)
    vm.wait_text('Save as PDF', d, timeout=15)
    time.sleep(1)
    vm.click(*d.grip)
    vm.key('esc')
    vm.wait_no_window('Print', timeout=15)
    time.sleep(2)
    vm.screendump('notes-after-the-dialog')
    vm.out('settings set ui.dark 0')
    vm.close_window(vm.window('Notes'))


def test_signing_out_closes_the_print_dialog(vm):
    w = vm.launch('photos %s/squares.bmp' % DOCS, 'squares.bmp', timeout=60)
    time.sleep(3)
    vm.click(*w.grip)
    vm.key('ctrl', 'p')
    vm.wait_window('Print', timeout=30)
    time.sleep(2)
    vm.out('session logout')
    vm.wait_no_window('Print', timeout=30)
    wait_for(lambda: 'photos' not in vm.out('ps'), 30, what="Photos to end")
