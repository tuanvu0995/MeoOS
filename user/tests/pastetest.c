/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * pastetest: one window that reads the clipboard when told to and prints every answer, for tools/paste-test.py
 * (docs/security/sandbox-design.md, "Paste"). Its File menu has one item, declared as the paste item under another label.
 * Typed:  c  put "hello" on the clipboard      h  only ask whether there is text
 *         b  read without the user pasting     l  wait 1.5 s before the reads of the next paste
 *         w  open another window before them   x  change the clipboard before them
 *         m  rename the menu 1.5 s from now    d  dim the menu item
 *         s  say "paste waiting" at the next paste and read 0.7 s later: the test puts a dialog or the lock
 *            screen in between, and takes it away again
 * Ctrl+V, Shift+Insert, the clipboard history's pick and the menu item read twice and print both answers. So does a
 * left click in the window: it stands for a choice in a menu that the app draws itself. */
#include "c3os.h"
#include "c3sys.h"
#include "win.h"
#include "sandbox.h"

__attribute__((used, section(".note.c3os"), aligned(4))) static const struct {
    uint32_t namesz, descsz, type;
    char owner[8];
    struct sbx_manifest manifest;
} note = { 5, sizeof(struct sbx_manifest), SBX_NOTE_TYPE, SBX_NOTE_OWNER,
           { SBX_MANIFEST_VERSION, sizeof(struct sbx_manifest), SBX_BIT(SBX_CLIPBOARD), 0, 0 } };

enum before { AT_ONCE, LATE, SLOW, FOCUS_LEFT, CLIPBOARD_CHANGED };

static void paste(const char *how, enum before before)
{
    if (before == LATE) sleep_ms(1500);
    uint32_t since = millis();
    if (before == SLOW) {
        printf("paste waiting\n");
        sleep_ms(700);
    }
    if (before == FOCUS_LEFT) win_close(win_create("Other", 120, 60));     /* the focus goes and comes back */
    if (before == CLIPBOARD_CHANGED) win_clip_set("other", 5);
    char text[32] = "", again[32];
    int size = win_clip_size(), n = win_clip_get(text, (int)sizeof(text) - 1);
    int second = win_clip_get(again, (int)sizeof(again));
    /* "intime": the reads came well before the paste ran out by itself, so a refusal is not just lateness */
    const char *timing = before != SLOW ? "" : millis() - since < 900 ? " intime" : " late";
    printf("paste %s%s size=%d get=%d [%s] again=%d\n", how, timing, size, n, n > 0 ? text : "", second);
}

int main(void)
{
    int id = win_create("PasteTest", 240, 120);
    if (id < 0) return 1;
    win_set_menus(id, "File\n\tOK\t\tp\n");
    win_present(id);
    printf("paste ready\n");
    enum before before = AT_ONCE;
    struct win_event ev;
    while (win_wait(id, &ev, WIN_WAIT_FOREVER) > 0) {
        const char *how = NULL;
        if (ev.type == WIN_EV_KEY && ev.down && ev.key == 'v' && (ev.mods & WIN_MOD_CTRL)) how = "key";
        if (ev.type == WIN_EV_KEY && ev.down && ev.key == WK_INSERT && (ev.mods & WIN_MOD_SHIFT)) how = "insert";
        if (ev.type == WIN_EV_KEY && ev.down && ev.key == WK_PASTE) how = "history";
        if (ev.type == WIN_EV_MOUSE_DOWN && ev.button == 1) how = "click";
        if (ev.type == WIN_EV_MENU) how = "menu";
        if (how) {
            paste(how, before);
            before = AT_ONCE;
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'c') {
            printf("paste set r=%d\n", win_clip_set("hello", 5));
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'h') {
            printf("paste has r=%d\n", win_clip_has());
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'b') {
            char text[32];
            int size = win_clip_size(), n = win_clip_get(text, (int)sizeof(text));
            printf("paste background size=%d get=%d\n", size, n);
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'l') {
            before = LATE;
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'w') {
            before = FOCUS_LEFT;
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'x') {
            before = CLIPBOARD_CHANGED;
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 's') {
            before = SLOW;
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'd') {
            win_set_menus(id, "File\n\t!OK\t\tp\n");
            printf("paste dimmed\n");
        } else if (ev.type == WIN_EV_CHAR && ev.ch == 'm') {
            sleep_ms(1500);                             /* the test opens the menu meanwhile */
            win_set_menus(id, "Files\n\tOK\t\tp\n");
        } else if (ev.type == WIN_EV_CLOSE) {
            win_close(id);
        }
    }
    return 0;
}
