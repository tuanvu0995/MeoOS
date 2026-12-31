/* Test build only (tools/session-test.py links it in with EXTRA_SRCS, it is never part of a normal image):
 * definitions that log each call of the hooks other parts of the system provide, then go on to the real one.
 *   user_secrets_remove()   and whether the account still exists at that moment
 *   svc_session_start/end() and the session state and whether the session's autostart app (counter) still runs
 * and the console command "sessiontest" for calls that have none in a normal image. */
#include "c3os.h"
#include "users.h"
#include "session.h"
#include "clipboard.h"
#include "win.h"
#include "../gui/gui_session.h"
#include <string.h>

static const char *counter(void)
{
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state != T_FREE && tasks[i].state != T_ZOMBIE && !strcmp(tasks[i].name, "counter")) return "running";
    return "not running";
}

/* The service manager defines the real ones, so the test build wraps them (-Wl,--wrap=...) */
void __real_svc_session_start(int uid);
void __real_svc_session_end(int uid);
void __wrap_svc_session_start(int uid);
void __wrap_svc_session_end(int uid);
void __wrap_svc_session_start(int uid)
{
    kprintf("[test] svc_session_start uid %d, state %d, counter %s\n", uid, session_state(), counter());
    __real_svc_session_start(uid);
}
void __wrap_svc_session_end(int uid)
{
    kprintf("[test] svc_session_end uid %d, state %d, counter %s\n", uid, session_state(), counter());
    __real_svc_session_end(uid);
}

/* KeyApp defines the real one, so the test build wraps it (-Wl,--wrap=user_secrets_remove) */
void __real_user_secrets_remove(int uid);
void __wrap_user_secrets_remove(int uid);
void __wrap_user_secrets_remove(int uid)
{
    struct user u;
    kprintf("[test] user_secrets_remove uid %d, account %s\n", uid, user_by_uid((uint16_t)uid, &u) ? "gone" : "still there");
    __real_user_secrets_remove(uid);
}

/* sessiontest verify <user> <password>: session_verify(), printed as "verify <result> wait <seconds>"
 * sessiontest clip secret|plain|size: put a secret or a plain item on the clipboard, or print its size
 * sessiontest state <user>: user_password_state() as a word
 * sessiontest setpw <user> <password>: user_change_password() by root, without a prompt
 * sessiontest grant <action> <target> <admin> <password> <used target>: session_admin_approve(), then
 *   session_admin_use() with the other target and with the right one twice: "grant <result> use <a> <b> <c>"
 * sessiontest autologin <user> 0|1: user_set_autologin() by root, "autologin <result>"
 * sessiontest lockframe: a magenta window, and after 3 s a lock right after the frame that shows its change
 * sessiontest lockidle: a magenta window that draws all the time, until the session is no longer active (the idle
 *   lock then comes in the middle of frames) */
/* "sessiontest idleunit <ms>": how long a minute of session.idle_lock_min is (gui/session.c) */
static uint32_t idle_unit_ms = 60000;
uint32_t session_idle_unit_ms(void) { return idle_unit_ms; }

APP(sessiontest, "verify <user> <password> | clip secret|plain|size | state <user> | setpw <user> <password> | grant <action> <target> <admin> <password> <used> | autologin <user> 0|1 | idleunit <ms> | lockframe | lockidle",
    "test build only: session calls")
{
    int wait = -1;
    if (argc == 3 && !strcmp(argv[1], "idleunit")) {
        idle_unit_ms = (uint32_t)atoi(argv[2]);
        printf("idleunit %u\n", (unsigned)idle_unit_ms);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "lockframe")) {
        int id = win_create("lockframe", 320, 200);
        struct gfx_surface s;
        if (id < 0 || win_surface(id, &s)) return 1;
        gfx_clear(&s, 0xFF00FF);
        win_present(id);
        task_sleep(3000);
        gfx_fill(&s, 0, 0, 16, 16, 0x00FF00);       /* a change, so that there is a frame to lock after */
        win_test_lock_after_frame();
        win_present(id);
        task_sleep(8000);
        win_close(id);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "lockidle")) {
        int id = win_create("lockidle", 320, 200);
        struct gfx_surface s;
        if (id < 0 || win_surface(id, &s)) return 1;
        gfx_clear(&s, 0xFF00FF);
        for (int i = 0; i < 5000 && session_state() == SESSION_ACTIVE; i++) {
            gfx_fill(&s, 0, 0, 16, 16, i & 1 ? 0x00FF00 : 0x0000FF);
            win_present(id);
            task_sleep(4);
        }
        task_sleep(5000);
        win_close(id);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "clip")) {
        if (!strcmp(argv[2], "secret")) clip_put_owned(CLIP_TEXT, "secret", 6, 1, 0, CLIP_SECRET);
        else if (!strcmp(argv[2], "plain")) clip_put(CLIP_TEXT, "plain", 5);
        printf("clip %d\n", clip_size(CLIP_TEXT));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "setpw")) {        /* user_change_password() without a prompt */
        printf("setpw %d\n", user_change_password(argv[2], NULL, argv[3]));
        return 0;
    }
    if (argc == 7 && !strcmp(argv[1], "grant")) {
        int r = session_admin_approve(argv[2], argv[3], argv[4], argv[5], NULL);
        int other = session_admin_use(argv[2], argv[6]), right = session_admin_use(argv[2], argv[3]);
        printf("grant %d use %d %d %d\n", r, other, right, session_admin_use(argv[2], argv[3]));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "autologin")) {
        printf("autologin %d\n", user_set_autologin(argv[2], argv[3][0] == '1'));
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "state")) {
        int st = user_password_state(argv[2]);
        printf("%s\n", st == PW_OK ? "password" : st == PW_EMPTY ? "empty" : st == PW_LOCKED ? "locked" : "no user");
        return 0;
    }
    if (argc != 4 || strcmp(argv[1], "verify")) return USAGE;
    int r = session_verify(argv[2], argv[3], &wait);
    printf("verify %d wait %d\n", r, wait);
    return 0;
}
