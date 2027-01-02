/* animtest: window transitions against what must interrupt them (docs/ui/animations.md, "Test"). Only in a test
 * build (make TESTS=1), with a composer attached in "composer mode scene" and a user signed in;
 * tools/anim-qemu-test.py drives it and types the keys.
 *   animtest <change> <prompt>   change: open close minimize restore maximize unmaximize
 *                                prompt: lock admin permission, appearing in the middle of the change
 *   animtest close-during | resize-during   the window goes, or changes size, while it moves
 *   animtest off                 with ui.animations off nothing moves
 *   animtest many                more windows than the composer has layers for: they still move
 *   animtest gone <change>       the composer ends or is late during the change (composetest animdie|animslow) */
#ifdef C3_TESTS
#include "c3os.h"
#include "win.h"
#include "session.h"
#include "settings.h"
#include "composer.h"
#include "winlayers.h"
#include "frame_test.h"
#include "gui_session.h"
#include "../include/confirm.h"
#include <string.h>

#define COLOUR  0xFF00FFu
#define MIDWAY  40              /* ms into a transition of 160 ms */

static int failed;

static void check(const char *what, bool ok)
{
    printf("animtest %s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}

static void fill(int id)
{
    struct gfx_surface s;
    if (!win_surface(id, &s)) gfx_clear(&s, COLOUR);
    win_present(id);
}

static int window(void)
{
    int id = win_create_ex(&(struct win_opts){ .size = sizeof(struct win_opts), .title = "animtest",
                                                .x = 80, .y = 90, .w = 320, .h = 220 });
    if (id >= 0) {
        win_set_resizable(id);              /* the maximize button does nothing otherwise */
        fill(id);
    }
    return id;
}

/* Is the screen the display server's picture, pointer and notifications aside? It may take a few frames. */
static bool screen_is_scene(void)
{
    int differ = -1;
    for (int i = 0; i < 20; i++) {
        task_sleep(100);
        differ = win_test_screen_differs();
        if (!differ) return true;
    }
    printf("animtest: %d pixels differ\n", differ);
    return false;
}

/* The window is made ready and the change begins. -1: no window. */
static int start(const char *change)
{
    int id = window();
    if (id < 0) return -1;
    if (!strcmp(change, "open")) return id;
    task_sleep(600);
    if (!strcmp(change, "close")) win_close(id);
    else if (!strcmp(change, "minimize")) win_test_minimize(id);
    else if (!strcmp(change, "restore")) { win_test_minimize(id); task_sleep(600); win_test_restore(id); }
    else if (!strcmp(change, "maximize")) win_test_maximize(id);
    else if (!strcmp(change, "unmaximize")) { win_test_maximize(id); fill(id); task_sleep(600); win_test_maximize(id); }
    else { win_close(id); return -1; }
    return id;
}

/* What was typed reached the window? */
static bool got_key(int id)
{
    struct win_event ev;
    bool key = false;
    while (win_wait(id, &ev, 0) == 1) key |= ev.type == WIN_EV_CHAR || ev.type == WIN_EV_KEY;
    return key;
}

static volatile int admin_answer;
static void ask_admin(void *arg)
{
    (void)arg;
    admin_answer = session_admin_request("user-add", "somebody");
}

static void interrupted(const char *change, const char *prompt, const char *user)
{
    int id = start(change);
    if (id < 0) { check("a window and a change", false); return; }
    task_sleep(MIDWAY);
    check("the change is running", win_test_anims() > 0);
    static const char *const lines[] = { "A test asks for a permission." };
    admin_answer = -100;
    if (!strcmp(prompt, "lock")) session_lock();
    else if (!strcmp(prompt, "admin")) task_create("askadmin", ask_admin, NULL, 8192, current_task->prio, NULL);
    else gui_confirm_show("Allow the test?", lines, 1, 30, true);
    /* the admin dialog opens in its own task: look once the prompt is up */
    for (int i = 0; i < 1000 && !strcmp(prompt, "admin") && !gui_trusted_prompt_showing(); i++) task_sleep(2);
    task_sleep(30);
    check("nothing moves any more", win_test_anims() == 0);
    for (int i = 0; i < 100 && composer_ready(); i++) task_sleep(2);    /* the prompt's frame may wait its turn */
    check("the composer does not draw", !composer_ready());
    check("the screen is the CPU's picture", screen_is_scene());
    check("... and stays so", (task_sleep(400), screen_is_scene()));
    bool open = strcmp(change, "close") != 0;
    if (open) got_key(id);
    printf("animtest: type\n");                         /* the test tool types "a" now */
    task_sleep(1500);
    check("the window gets no key", !open || !got_key(id));
    if (!strcmp(prompt, "admin")) {
        printf("animtest: escape\n");                   /* ... and Escape */
        for (int i = 0; i < 50 && admin_answer == -100; i++) task_sleep(100);
        check("the prompt got the key", admin_answer == SESSION_ADMIN_CANCELLED);
    } else if (!strcmp(prompt, "permission")) {
        gui_confirm_close();
    } else {
        if (open) win_close(id);            /* a log out ends whoever still has a window, this test too */
        check("signed out again", !session_logout());
        for (int i = 0; i < 100 && session_state() != SESSION_NONE; i++) task_sleep(100);
        task_sleep(500);
        int in = -1;                        /* refused until the log out has finished its work */
        for (int i = 0; i < 100 && (in = session_login(user, 0)); i++) task_sleep(100);
        check("signed in again", !in);
        task_sleep(1500);
        return;
    }
    if (open) win_close(id);
    task_sleep(600);
}

static void during(bool close)
{
    int id = window();
    task_sleep(MIDWAY);
    check("the window is opening", win_test_anims() > 0);
    if (close) win_close(id);
    else win_resize(id, 420, 260);
    task_sleep(600);
    check("nothing moves any more", win_test_anims() == 0);
    if (!close) fill(id);
    check("the screen is whole", screen_is_scene());
    if (!close) win_close(id);
    task_sleep(600);
}

static void off(void)
{
    int was = setting_get_int("ui.animations", 1);
    setting_set_int("ui.animations", 0);
    task_sleep(300);
    int id = window();
    task_sleep(MIDWAY);
    check("off: opening moves nothing", win_test_anims() == 0);
    win_test_maximize(id);
    task_sleep(MIDWAY);
    check("off: maximizing moves nothing", win_test_anims() == 0);
    win_close(id);
    task_sleep(MIDWAY);
    check("off: closing moves nothing", win_test_anims() == 0);
    check("the screen is whole", screen_is_scene());
    setting_set_int("ui.animations", was);
}

/* One window more than there are layers, opened while the one before still moves: the CPU takes over */
static void many(void)
{
    int id[WINLAYERS_MAX + 1];
    for (int i = 0; i < WINLAYERS_MAX; i++) id[i] = window();
    task_sleep(MIDWAY);
    id[WINLAYERS_MAX] = window();
    task_sleep(MIDWAY);
    check("many: a window opens with a movement", win_test_anims() > 0);
    task_sleep(600);
    check("many: the screen is whole", screen_is_scene());
    win_close(id[WINLAYERS_MAX]);
    task_sleep(MIDWAY);
    check("many: closing moves too", win_test_anims() > 0);
    for (int i = 0; i < WINLAYERS_MAX; i++) win_close(id[i]);
    task_sleep(600);
    check("many: nothing moves any more", win_test_anims() == 0);
    check("many: the screen is whole afterwards", screen_is_scene());
}

static void gone(const char *change)
{
    int id = start(change);
    if (id < 0) { check("a window and a change", false); return; }
    task_sleep(1500);                                   /* the composer ended or stalled at the first layer */
    check("nothing moves any more", win_test_anims() == 0);
    check("the screen is the CPU's picture", screen_is_scene());
    if (strcmp(change, "close")) win_close(id);
}

APP(animtest, "<change> <prompt> [user] | close-during | resize-during | off | many | gone <change>",
    "test: window transitions and what interrupts them (docs/ui/animations.md)")
{
    failed = 0;
    if (argc >= 3 && !strcmp(argv[1], "gone")) gone(argv[2]);
    else {
        check("a composer draws the screen", composer_ready && composer_ready());
        if (argc == 2 && !strcmp(argv[1], "off")) off();
        else if (argc == 2 && !strcmp(argv[1], "many")) many();
        else if (argc == 2) during(!strcmp(argv[1], "close-during"));
        else if (argc >= 3) interrupted(argv[1], argv[2], argc > 3 ? argv[3] : "tester");
        else return USAGE;
    }
    printf("animtest done, %d failed\n", failed);
    return failed != 0;
}
#endif
