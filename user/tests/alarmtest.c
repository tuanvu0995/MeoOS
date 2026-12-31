/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * The four alarm system calls from a process (include/alarm.h, proc/sys_alarm.c): set, replace, list,
 * cancel, dismiss, bad pointers, bad values, the limit of 16 entries, and that another app's entries cannot
 * be seen or removed. tools/alarm-test.py creates an entry with the key "other" under the app "alarm"
 * before it runs this program. Prints one line per check and "alarmtest: all ok" or "alarmtest: N failed".
 *
 *   alarmtest          the checks; leaves no entry behind
 *   alarmtest leave    only sets two entries ("left", far away, and "left-soon", in 20 s) and ends: the test
 *                      then boots an image without this program and expects both to be dropped unseen */
#include "c3os.h"
#include "testarch.h"   /* user/tests/arch/<arch>/ */
#include "c3sys.h"
#include "alarm.h"

#define E_NOENT (-2)
#define E_FAULT (-14)
#define E_INVAL (-22)
#define E_NOSPC (-28)
#define BAD_LOW  0x1000         /* not mapped in any process */
#define BAD_KERN KERNEL_ADDRESS

static int bad;
#define CHECK(what, ok) do { if (ok) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); bad++; } } while (0)

static struct alarm list[ALARM_PER_APP];

static struct alarm relative(const char *key, const char *title)
{
    struct alarm a;
    memset(&a, 0, sizeof(a));
    strlcpy(a.key, key, sizeof(a.key));
    strlcpy(a.title, title, sizeof(a.title));
    a.kind = ALARM_RELATIVE;
    a.when = 9000;
    return a;
}

static int find(int n, const char *key)
{
    for (int i = 0; i < n; i++) if (!strcmp(list[i].key, key)) return i;
    return -1;
}

int main(int argc, char **argv)
{
    struct alarm a = relative("one", "First title"), b;
    char key[48];
    int n, at;

    if (argc == 2 && !strcmp(argv[1], "leave")) {
        b = relative("left", "Left behind");
        a = relative("left-soon", "Left behind, due soon");
        a.when = 20;
        n = alarm_app_set(&a) == 0 && alarm_app_set(&b) == 0;
        printf(n ? "alarmtest: left two entries\n" : "alarmtest: could not set the entries\n");
        return n ? 0 : 1;
    }

    /* start from nothing: a run that was cut short may have left entries */
    for (n = alarm_app_list(list, ALARM_PER_APP); n > 0; n--) alarm_app_cancel(list[n - 1].key);

    CHECK("set", alarm_app_set(&a) == 0);
    n = alarm_app_list(list, ALARM_PER_APP);
    CHECK("list has it", n == 1 && !strcmp(list[0].key, "one") && !strcmp(list[0].title, "First title") &&
                         list[0].kind == ALARM_RELATIVE && list[0].state == ALARM_ARMED_ST && list[0].reserved == 0);
    a = relative("one", "Second title");
    CHECK("set replaces by key", alarm_app_set(&a) == 0 && alarm_app_list(list, ALARM_PER_APP) == 1 &&
                                 !strcmp(list[0].title, "Second title"));
    b = relative("daily", "Every day");
    b.kind = ALARM_REPEAT;
    b.when = 0;
    b.weekdays = 0x7f;
    b.minute_of_day = 7 * 60;
    CHECK("repeating entry", alarm_app_set(&b) == 0 && alarm_app_list(list, ALARM_PER_APP) == 2 &&
                             (at = find(2, "daily")) >= 0 && list[at].minute_of_day == 420 && list[at].weekdays == 0x7f);

    CHECK("another app's entries are not listed", find(alarm_app_list(list, ALARM_PER_APP), "other") < 0);
    CHECK("another app's entry cannot be cancelled", alarm_app_cancel("other") == E_NOENT);
    b = relative("other", "Mine, same key");
    CHECK("the same key is a different entry here", alarm_app_set(&b) == 0 && alarm_app_cancel("other") == 0);

    CHECK("dismiss: not ringing", alarm_app_dismiss("one", 0) == E_INVAL && alarm_app_dismiss("one", 1) == E_INVAL);
    CHECK("dismiss: unknown key", alarm_app_dismiss("nosuch", 0) == E_NOENT);
    CHECK("cancel", alarm_app_cancel("daily") == 0 && alarm_app_cancel("daily") == E_NOENT);

    CHECK("bad pointer: set", SC1(C3_alarm_set, BAD_LOW) == E_FAULT && SC1(C3_alarm_set, BAD_KERN) == E_FAULT);
    CHECK("bad pointer: cancel, dismiss", SC1(C3_alarm_cancel, BAD_LOW) == E_FAULT && SC2(C3_alarm_dismiss, BAD_KERN, 0) == E_FAULT);
    CHECK("bad pointer: list", SC2(C3_alarm_list, BAD_LOW, ALARM_PER_APP) == E_FAULT &&
                               SC2(C3_alarm_list, BAD_KERN, ALARM_PER_APP) == E_FAULT);
    CHECK("list with room for none", SC2(C3_alarm_list, BAD_LOW, 0) == 0);

    b = relative("Bad_Key", "x");
    CHECK("bad key characters", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    memset(b.key, 'k', sizeof(b.key));
    CHECK("key without an end", alarm_app_set(&b) == E_INVAL);
    memset(key, 'k', sizeof(key) - 1);
    key[sizeof(key) - 1] = 0;
    CHECK("key too long", alarm_app_cancel(key) == E_INVAL);
    b = relative("k", "");
    CHECK("empty title", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    memset(b.title, 't', sizeof(b.title));
    CHECK("title without an end", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    b.flags = 0x80;
    CHECK("unknown flag", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    b.kind = 9;
    CHECK("unknown kind", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    b.reserved = 1;
    CHECK("reserved field set", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    b.when = 0;
    CHECK("relative time of 0", alarm_app_set(&b) == E_INVAL);
    b = relative("k", "x");
    b.kind = ALARM_REPEAT;
    b.minute_of_day = 1440;
    CHECK("minute of day out of range", alarm_app_set(&b) == E_INVAL);
    CHECK("nothing of that was stored", alarm_app_list(list, ALARM_PER_APP) == 1);

    int ok = 0;                                     /* "one" is there: 15 more fit */
    for (int i = 1; i < ALARM_PER_APP; i++) {
        strlcpy(key, "fill-00", sizeof(key));
        key[5] = (char)('0' + i / 10);
        key[6] = (char)('0' + i % 10);
        b = relative(key, "filler");
        if (alarm_app_set(&b) == 0) ok++;
    }
    b = relative("one-too-many", "x");
    CHECK("16 entries fit, the 17th does not", ok == ALARM_PER_APP - 1 && alarm_app_set(&b) == E_NOSPC);
    a = relative("one", "Third title");
    CHECK("a full table still replaces", alarm_app_set(&a) == 0);
    CHECK("list is bounded by max", alarm_app_list(list, 4) == 4 && alarm_app_list(list, ALARM_PER_APP) == ALARM_PER_APP &&
                                    SC2(C3_alarm_list, list, 1000) == ALARM_PER_APP);

    for (n = alarm_app_list(list, ALARM_PER_APP); n > 0; n--) alarm_app_cancel(list[n - 1].key);
    CHECK("all cancelled", alarm_app_list(list, ALARM_PER_APP) == 0);

    if (bad) printf("alarmtest: %d failed\n", bad); else printf("alarmtest: all ok\n");
    return bad ? 1 : 0;
}
