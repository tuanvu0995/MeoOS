/* Host-side tests for gui/notify_core.c: request validation, text rules, the queue of live entries. */
#include <string.h>
#include "test.h"
#include "notify_core.h"

static void on_action(uint32_t id, int action, void *ctx) { (void)id; (void)action; (void)ctx; }

static struct notify_req req(uint8_t flags)
{
    struct notify_req r = { .app = "clock", .system = true, .kind = NOTIFY_WARNING, .flags = flags, .title = "Wake up",
                            .body = "07:00", .action = { "Snooze", "Stop" }, .open_args = "--alarm a1",
                            .on_action = on_action };
    return r;
}

static void test_text(void)
{
    SECTION("text and names");
    char d[8];
    notify_copy_text(d, sizeof(d), "abc", 8);
    CHECK(!strcmp(d, "abc"));
    notify_copy_text(d, sizeof(d), "abcdefghij", 10);
    CHECK(!strcmp(d, "abcdefg"));
    notify_copy_text(d, sizeof(d), "abcdef\xc3\xa9", 8);        /* the character does not fit whole */
    CHECK(!strcmp(d, "abcdef"));
    notify_copy_text(d, sizeof(d), "a\nb\x1b", 4);
    CHECK(!strcmp(d, "a b "));
    notify_copy_text(d, sizeof(d), "a\x7f\xc2\x85" "b", 8);     /* DEL and a C1 control */
    CHECK(!strcmp(d, "a   b"));
    notify_copy_text(d, sizeof(d), "a\xe2\x80\xa8" "b", 8);     /* U+2028, a line break */
    CHECK(!strcmp(d, "a   b"));
    notify_copy_text(d, sizeof(d), NULL, 5);
    CHECK(!d[0]);
    notify_copy_text(d, sizeof(d), "abc", -1);
    CHECK(!d[0]);

    CHECK(notify_name_ok("clock") && notify_name_ok("a") && notify_name_ok("My_app.2"));
    CHECK(notify_name_ok("0123456789012345678901234567890"));           /* 31: a full app id */
    CHECK(!notify_name_ok("01234567890123456789012345678901"));
    CHECK(!notify_name_ok("") && !notify_name_ok(NULL) && !notify_name_ok("a b") && !notify_name_ok("a/b") && !notify_name_ok("a:b"));

    CHECK(notify_kind_ok(NOTIFY_ERROR) == NOTIFY_ERROR);
    CHECK(notify_kind_ok(NOTIFY_KINDS) == NOTIFY_INFO && notify_kind_ok(-1) == NOTIFY_INFO);
}

static int prepare_args(const char *args)
{
    struct live_entry e;
    struct notify_req r = req(0);
    r.open_args = args;
    int res = live_prepare(&e, &r);
    if (res == NOTIFY_OK) CHECK(!strcmp(e.open_args, args ? args : ""));
    return res;
}

static int prepare_labels(const char *first, const char *second)
{
    struct live_entry e;
    struct notify_req r = req(0);
    r.action[0] = first;
    r.action[1] = second;
    return live_prepare(&e, &r);
}

static void test_prepare(void)
{
    SECTION("requests");
    struct live_entry e;
    int ctx;
    struct notify_req r = req(NOTIFY_F_STICKY | NOTIFY_F_ALARM);
    r.ctx = &ctx;
    CHECK(live_prepare(&e, &r) == NOTIFY_OK);
    CHECK(!strcmp(e.item.app, "clock") && !strcmp(e.item.title, "Wake up") && !strcmp(e.item.body, "07:00"));
    CHECK(e.item.kind == NOTIFY_WARNING && e.item.system == 1 && e.flags == (NOTIFY_F_STICKY | NOTIFY_F_ALARM) && !e.seen);
    CHECK(!strcmp(e.action[0], "Snooze") && !strcmp(e.action[1], "Stop") && !strcmp(e.open_args, "--alarm a1"));
    CHECK(e.on_action == on_action && e.ctx == &ctx);
    r.system = false;
    CHECK(live_prepare(&e, &r) == NOTIFY_OK && e.item.system == 0);

    CHECK(live_prepare(&e, NULL) == NOTIFY_INVAL);
    r = req(0); r.app = "a b";          CHECK(live_prepare(&e, &r) == NOTIFY_INVAL);
    r = req(0); r.app = NULL;           CHECK(live_prepare(&e, &r) == NOTIFY_INVAL);
    r = req(0); r.title = NULL;         CHECK(live_prepare(&e, &r) == NOTIFY_INVAL);
    r = req(0); r.title = "";           CHECK(live_prepare(&e, &r) == NOTIFY_INVAL);
    r = req(0); r.body = NULL;          CHECK(live_prepare(&e, &r) == NOTIFY_OK && !e.item.body[0]);
    r = req(4);                         CHECK(live_prepare(&e, &r) == NOTIFY_INVAL);
    r = req(0); r.kind = 200;           CHECK(live_prepare(&e, &r) == NOTIFY_OK && e.item.kind == NOTIFY_INFO);

    CHECK(prepare_labels(NULL, NULL) == NOTIFY_OK);
    CHECK(prepare_labels("Stop", NULL) == NOTIFY_OK);
    CHECK(prepare_labels(NULL, "Stop") == NOTIFY_INVAL);
    CHECK(prepare_labels("123456789012345", "123456789012345") == NOTIFY_OK);
    CHECK(prepare_labels("1234567890123456", NULL) == NOTIFY_INVAL);
    CHECK(prepare_labels("Stop", "1234567890123456") == NOTIFY_INVAL);
    CHECK(prepare_labels("", NULL) == NOTIFY_INVAL && prepare_labels("a\nb", NULL) == NOTIFY_INVAL);

    CHECK(prepare_args(NULL) == NOTIFY_OK);
    CHECK(prepare_args("--alarm 7-b c") == NOTIFY_OK);
    CHECK(prepare_args("12345678901234567890123456789012345678901234567") == NOTIFY_OK);        /* 47 */
    CHECK(prepare_args("123456789012345678901234567890123456789012345678") == NOTIFY_INVAL);
    const char *bad[] = { "", " ", " a", "a ", "a  b", "A", "a;b", "a&b", "a|b", "$a", "`a`", "a>b", "a/b", "a.b", "a_b",
                          "\"a\"", "a\nb", "a\tb", "caf\xc3\xa9" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(prepare_args(bad[i]) == NOTIFY_INVAL);
}

static uint32_t add(struct live_queue *q, uint8_t flags)
{
    struct live_entry e;
    struct notify_req r = req(flags);
    CHECK(live_prepare(&e, &r) == NOTIFY_OK);
    return live_add(q, &e);
}

static void test_queue(void)
{
    SECTION("queue: 3 on screen, 5 waiting, one taker");
    static struct live_queue q;
    struct live_entry out[NOTIFY_LIVE_VISIBLE], e;
    uint32_t id[NOTIFY_LIVE_MAX];
    CHECK(NOTIFY_LIVE_VISIBLE == 3 && NOTIFY_LIVE_MAX == 8);
    CHECK(live_show(&q, 0, false, out) == 0 && !live_take(&q, 1, &e) && !live_take(&q, 0, &e));
    for (int i = 0; i < NOTIFY_LIVE_MAX; i++) {
        id[i] = add(&q, NOTIFY_F_STICKY);
        CHECK(id[i] != 0 && (i == 0 || id[i] != id[i - 1]));
    }
    CHECK(add(&q, NOTIFY_F_STICKY) == 0 && q.n == NOTIFY_LIVE_MAX);
    CHECK(live_show(&q, 0, false, out) == 3 && out[0].id == id[0] && out[2].id == id[2]);

    CHECK(live_take(&q, id[1], &e) && e.id == id[1] && !strcmp(e.item.title, "Wake up"));
    CHECK(!live_take(&q, id[1], &e));                                   /* the second taker gets nothing */
    CHECK(live_show(&q, 0, false, out) == 3 && out[0].id == id[0] && out[1].id == id[2] && out[2].id == id[3]);
    CHECK(live_take(&q, id[7], NULL) && live_take(&q, id[5], NULL));    /* waiting entries can be closed too */
    uint32_t again = add(&q, NOTIFY_F_STICKY);
    CHECK(again != 0 && q.n == 6 && q.e[5].id == again);
    CHECK(!live_expire(&q, 0x7fffffffu, false) && !live_expire(&q, 0, true) && q.n == 6);       /* sticky */
    while (q.n) CHECK(live_take(&q, q.e[0].id, NULL));
    CHECK(live_show(&q, 0, false, out) == 0);

    q.last_id = 0xffffffffu;                                            /* 0 is never an id */
    CHECK(add(&q, NOTIFY_F_STICKY) == 1);
}

static void test_dnd(void)
{
    SECTION("Do Not Disturb");
    static struct live_queue q;
    struct live_entry out[NOTIFY_LIVE_VISIBLE];
    uint32_t quiet = add(&q, NOTIFY_F_STICKY), alarm = add(&q, NOTIFY_F_STICKY | NOTIFY_F_ALARM);
    CHECK(live_show(&q, 0, true, out) == 1 && out[0].id == alarm);
    CHECK(live_show(&q, 0, false, out) == 2 && out[0].id == quiet && out[1].id == alarm);
    add(&q, 0);
    CHECK(live_expire(&q, 0, true) && q.n == 2);                        /* an ordinary one is not kept for later */
}

static void test_timeout(void)
{
    SECTION("timeout of entries without STICKY");
    static struct live_queue q;
    struct live_entry out[NOTIFY_LIVE_VISIBLE];
    uint32_t t = 0xffffff00u;                                           /* the millisecond counter wraps on the way */
    uint32_t id = add(&q, 0);
    CHECK(!live_expire(&q, t + 100000, false));                         /* its time starts when it is first shown */
    CHECK(live_show(&q, t, false, out) == 1 && out[0].id == id);
    CHECK(live_show(&q, t + 1000, false, out) == 1);                    /* ... and only once */
    CHECK(!live_expire(&q, t + NOTIFY_TOAST_MS - 1, false));
    CHECK(live_expire(&q, t + NOTIFY_TOAST_MS, false) && q.n == 0);
}

static void test_alarms(void)
{
    SECTION("alarms for the lock screen");
    static struct live_queue q;
    struct notify_alarm a[NOTIFY_LIVE_MAX];
    struct live_entry e;
    CHECK(live_alarms(&q, a, NOTIFY_LIVE_MAX) == 0);
    uint32_t other = add(&q, NOTIFY_F_STICKY), first = add(&q, NOTIFY_F_STICKY | NOTIFY_F_ALARM);
    add(&q, 0);
    uint32_t second = add(&q, NOTIFY_F_ALARM);                          /* waiting, and without STICKY */

    memset(a, 0xff, sizeof(a));
    CHECK(live_alarms(&q, a, NOTIFY_LIVE_MAX) == 2 && a[0].id == first && a[1].id == second);   /* oldest first */
    CHECK(a[0].system && !strcmp(a[0].app, "clock") && !strcmp(a[0].title, "Wake up") && !strcmp(a[0].body, "07:00"));
    CHECK(!strcmp(a[0].action[0], "Snooze") && !strcmp(a[0].action[1], "Stop"));
    CHECK(live_alarms(&q, a, 1) == 1 && a[0].id == first && live_alarms(&q, a, 0) == 0);
    CHECK(!q.e[1].seen && !q.e[3].seen);                                /* reading starts no time */

    CHECK(!live_take_alarm(&q, other, 0, &e) && q.n == 4);              /* not an alarm */
    CHECK(!live_take_alarm(&q, first, 2, &e) && !live_take_alarm(&q, first, -1, &e) && q.n == 4);
    CHECK(!live_take_alarm(&q, 0, 0, &e) && !live_take_alarm(&q, second + 100, 0, &e) && q.n == 4);
    CHECK(live_take_alarm(&q, first, 1, &e) && e.id == first && e.on_action == on_action && q.n == 3);
    CHECK(!live_take_alarm(&q, first, 1, &e) && !live_take(&q, first, NULL));                   /* one taker */
    CHECK(live_take(&q, second, NULL) && !live_take_alarm(&q, second, 0, &e));                  /* closed first */

    struct notify_req r = req(NOTIFY_F_STICKY | NOTIFY_F_ALARM);
    r.action[1] = NULL;
    r.system = false;
    CHECK(live_prepare(&e, &r) == NOTIFY_OK);
    uint32_t one = live_add(&q, &e);
    CHECK(live_alarms(&q, a, NOTIFY_LIVE_MAX) == 1 && !a[0].system && !a[0].action[1][0]);
    CHECK(!live_take_alarm(&q, one, 1, &e) && live_take_alarm(&q, one, 0, &e));                 /* no second button */
    CHECK(live_alarms(&q, a, NOTIFY_LIVE_MAX) == 0 && q.n == 2);
}

int main(void)
{
    test_text();
    test_prepare();
    test_queue();
    test_dnd();
    test_timeout();
    test_alarms();
    return test_end("notify");
}
