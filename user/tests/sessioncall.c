/* Self-test of the session system calls (include/session_syscall.h), used by tools/session-test.py:
 *   sessioncall state                    "state <n> locks <n>"
 *   sessioncall verify <user> <password> "verify <result> wait <seconds>"
 *   sessioncall passwd <user> <old> <new> "passwd <result> wait <seconds>"
 *   sessioncall adduser <name>           asks for consent with the dialog in between:
 *                                        "admin <answer> add <before> <after> <again>" (0 = the user was added)
 *   sessioncall ask <action> <target>    "admin <answer>"
 *   sessioncall poweroff | reboot        "power <result>" when refused; else the machine goes
 *   sessioncall fullname <user> <name>   "fullname <result>"
 *   sessioncall autologin <user> 0|1     "autologin <result>"
 *   sessioncall picture <user> <number>  "picture <result>"
 *   sessioncall image <user>             one plain colour as the user's own picture: "image <result> <bad pointer>"
 *   sessioncall lock | logout            "<call> <result>"
 *   sessioncall inhibit <seconds>        a window that holds off the idle lock: "inhibit <own> <no such window>"
 *   sessioncall bad                      calls with bad pointers and an over-long password: "bad <a> <b> <c>" */
#include "c3os.h"
#include "win.h"
#include "c3sys.h"
#include "session_syscall.h"

int session_state(void);
uint32_t session_lock_count(void);
int session_lock(void);
int session_logout(void);
int sys_user_add(const char *name);
int sys_power(int restart);
int user_set_full_name(const char *name, const char *full);
int user_set_autologin(const char *name, bool on);
int user_set_picture(const char *name, int id);
int user_set_picture_image(const char *name, const uint32_t *pixels);
int session_admin_request(const char *action, const char *target);
int session_verify(const char *user, const char *password, int *wait_s);
int session_change_password(const char *user, const char *old_password, const char *new_password, int *wait_s);
int session_idle_inhibit(int window, bool on);

int main(int argc, char **argv)
{
    int wait = -1;
    if (argc == 3 && !strcmp(argv[1], "inhibit")) {
        int w = win_create("Held awake", 200, 100);
        printf("inhibit %d %d\n", session_idle_inhibit(w, true), session_idle_inhibit(w + 1000, true));
        sleep_ms((uint32_t)atoi(argv[2]) * 1000);
    } else if (argc == 2 && !strcmp(argv[1], "state")) printf("state %d locks %u\n", session_state(), (unsigned)session_lock_count());
    else if (argc == 4 && !strcmp(argv[1], "verify")) {
        int r = session_verify(argv[2], argv[3], &wait);
        printf("verify %d wait %d\n", r, wait);
    } else if (argc == 5 && !strcmp(argv[1], "passwd")) {
        int r = session_change_password(argv[2], argv[3], argv[4], &wait);
        printf("passwd %d wait %d\n", r, wait);
    } else if (argc == 3 && !strcmp(argv[1], "adduser")) {
        int before = sys_user_add(argv[2]) < 0;
        int answer = session_admin_request("user-add", argv[2]);
        int after = sys_user_add(argv[2]) < 0;
        int again = sys_user_add("second") < 0;         /* the consent was for one name, once */
        printf("admin %d add %d %d %d\n", answer, before, after, again);
    } else if (argc == 4 && !strcmp(argv[1], "ask")) {
        printf("admin %d\n", session_admin_request(argv[2], argv[3]));
    } else if (argc == 2 && (!strcmp(argv[1], "poweroff") || !strcmp(argv[1], "reboot"))) {
        printf("power %d\n", sys_power(!strcmp(argv[1], "reboot")));
    } else if (argc == 4 && !strcmp(argv[1], "fullname")) {
        printf("fullname %d\n", user_set_full_name(argv[2], argv[3]));
    } else if (argc == 3 && !strcmp(argv[1], "image")) {
        static uint32_t pixels[48 * 48];
        for (unsigned i = 0; i < sizeof(pixels) / sizeof(pixels[0]); i++) pixels[i] = 0x336699;
        int r = user_set_picture_image(argv[2], pixels);
        printf("image %d %d\n", r, user_set_picture_image(argv[2], (const uint32_t *)16));
    } else if (argc == 4 && !strcmp(argv[1], "picture")) {
        printf("picture %d\n", user_set_picture(argv[2], atoi(argv[3])));
    } else if (argc == 4 && !strcmp(argv[1], "autologin")) {
        printf("autologin %d\n", user_set_autologin(argv[2], argv[3][0] == '1'));
    } else if (argc == 2 && !strcmp(argv[1], "lock")) printf("lock %d\n", session_lock());
    else if (argc == 2 && !strcmp(argv[1], "logout")) printf("logout %d\n", session_logout());
    else if (argc == 2 && !strcmp(argv[1], "bad")) {
        char longpw[200];
        memset(longpw, 'x', sizeof(longpw) - 1);
        longpw[sizeof(longpw) - 1] = 0;
        long a = SC3(C3_session_verify, 1, "x", 0), b = SC3(C3_session_verify, "root", 1, 0), c = SC3(C3_session_verify, "root", longpw, 0);
        printf("bad %d %d %d\n", a < 0, b < 0, c < 0);
    } else { printf("usage: sessioncall state | verify <user> <password> | passwd <user> <old> <new> | adduser <name> | ask <action> <target> | poweroff | reboot | lock | logout | bad\n"); return 2; }
    return 0;
}
