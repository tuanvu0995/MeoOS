/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * winmany: many windows in one process, for tools/window-limit-test.py. It prints one line for every check
 * ("winmany ok ..." or "winmany FAIL ...") and ends every mode but `hold` with "winmany done".
 *   winmany hold N [W H]    open N windows and keep them (stops at the first refusal; says how many opened)
 *   winmany fill W H        open windows until one is refused, close one, open one again, then keep them
 *   winmany churn N         open N, close them in a shuffled order, open half again, close all
 *   winmany waiter N        a thread waits on a window while it is closed, and on N windows at once
 *   winmany hog KB          take KB of memory, touch it, keep it */
#include "c3os.h"
#include "win.h"
#include "c3thread.h"

#define MANY 4096

static int ids[MANY];

static void check(const char *name, bool ok) { printf("winmany %s %s\n", ok ? "ok" : "FAIL", name); }

static int open_n(int n, int w, int h)
{
    int got = 0;
    while (got < n && got < MANY) {
        int id = win_create("many", w, h);
        if (id < 0) break;
        ids[got++] = id;
    }
    return got;
}

static uint32_t rnd = 12345;
static int pick(int n) { rnd = rnd * 1103515245u + 12345u; return (int)((rnd >> 16) % (uint32_t)n); }

static void shuffle(int n)
{
    for (int i = n - 1; i > 0; i--) {
        int k = pick(i + 1), t = ids[i];
        ids[i] = ids[k];
        ids[k] = t;
    }
}

static bool all_drawable(int n)
{
    for (int i = 0; i < n; i++) {
        struct gfx_surface s;
        if (win_surface(ids[i], &s)) return false;
        s.px[0] = 0;
        win_present(ids[i]);
    }
    return true;
}

static void churn(int n)
{
    int got = open_n(n, 120, 80);
    check("all windows open", got == n);
    bool unique = true;
    for (int i = 1; i < got; i++) unique = unique && ids[i] > ids[i - 1];
    check("ids are new each time", unique);
    check("every window has its pixels", all_drawable(got));
    shuffle(got);
    for (int i = 0; i < got / 2; i++) win_close(ids[i]);
    bool rest = true;
    struct win_rect r;
    for (int i = 0; i < got; i++) rest = rest && !win_get_rect(ids[i], &r) == (i >= got / 2);
    check("closing some leaves exactly the others", rest);
    for (int i = 0; i < got / 2; i++) ids[i] = win_create("many again", 120, 80);
    bool back = true;
    for (int i = 0; i < got / 2; i++) back = back && ids[i] >= 0;
    check("the closed ones open again", back);
    shuffle(got);
    for (int i = 0; i < got; i++) win_close(ids[i]);
}

static volatile int waited = 99, waiting_on;

static void *waiter(void *arg)
{
    (void)arg;
    struct win_event ev;
    int r;
    while ((r = win_wait(waiting_on, &ev, 5000)) == 1) {}
    waited = r;
    return NULL;
}

static void waiters(int n)
{
    bool ok = true;
    for (int k = 0; k < 50 && ok; k++) {
        struct c3_thread *t;
        waiting_on = win_create("waited", 120, 80);
        waited = 99;
        if (waiting_on < 0 || c3_thread_create(&t, waiter, NULL, 0)) { ok = false; break; }
        sleep_ms((uint32_t)(k % 5) * 4);
        win_close(waiting_on);
        c3_thread_join(t);
        ok = waited == -1;
    }
    check("a waiter returns when its window closes", ok);

    int got = open_n(n, 120, 80);
    check("windows for wait_any", got == n);
    struct win_event ev;
    for (int i = 0; i < got; i++) while (win_wait(ids[i], &ev, 0) == 1) {}
    check("wait_any over all of them times out", win_wait_any(ids, got, 50) == 0);
    int gone = ids[got / 2];
    win_close(gone);                    /* the library forgets it, so wait_any names it at once */
    check("wait_any names a window that is gone", win_wait_any(ids, got, 1000) == gone);
    for (int i = 0; i < got; i++) win_close(ids[i]);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    int n = argc > 2 ? atoi(argv[2]) : 0;
    if (!strcmp(mode, "hold")) {
        int w = argc > 4 ? atoi(argv[3]) : 120, h = argc > 4 ? atoi(argv[4]) : 80;
        printf("winmany held %d\n", open_n(n, w, h));
    } else if (!strcmp(mode, "fill")) {
        int h = argc > 3 ? atoi(argv[3]) : 80;
        int got = open_n(MANY, n, h);
        printf("winmany filled %d\n", got);
        if (got) {
            win_close(ids[got - 1]);
            ids[got - 1] = win_create("many", n, h);
            check("after a close one more opens", ids[got - 1] >= 0);
        }
        printf("winmany held %d\n", got);
    } else if (!strcmp(mode, "churn")) {
        churn(n);
        printf("winmany done\n");
        return 0;
    } else if (!strcmp(mode, "waiter")) {
        waiters(n);
        printf("winmany done\n");
        return 0;
    } else if (!strcmp(mode, "hog")) {
        char *p = malloc((size_t)n * 1024);
        if (p) for (size_t at = 0; at < (size_t)n * 1024; at += 4096) p[at] = 1;
        printf("winmany held %d\n", p ? n : 0);
    } else {
        printf("winmany: unknown mode\n");
        return 1;
    }
    for (;;) sleep_ms(1000);
}
