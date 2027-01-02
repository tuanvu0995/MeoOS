/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * webpwtest: one window that asks KeyApp to save and to fill a web password and prints how each request ended,
 * for tools/keyapp-web-test.py (docs/security/keyapp-design.md, "Web passwords"). The test installs it as a package
 * signed by the vendor, because only such a program may ask.
 * Typed:  s  save sam / hunter2       u  save a new password for sam     f  fill, any account
 *         o  fill for the http origin x  a bad origin                    l  fill 1.5 s after the key press
 *         c  save, then take the question back          t  two saves from one key press */
#include "c3os.h"
#include "c3sys.h"
#include "win.h"
#include "keyapp.h"

#define SITE "https://shop.example"

static int request(int win, uint32_t kind, const char *origin, const char *account, const char *secret)
{
    static struct c3_keyapp_ask a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.kind = kind;
    strlcpy(a.origin, origin, sizeof(a.origin));
    strlcpy(a.account, account, sizeof(a.account));
    strlcpy(a.secret, secret, sizeof(a.secret));
    int r = keyapp_ask(win, &a);
    printf("webpw ask %d\n", r > 0 ? 0 : r);
    return r;
}

int main(void)
{
    int id = win_create("WebPw", 360, 200);
    if (id < 0) return 1;
    win_present(id);
    printf("webpw ready\n");
    struct win_event ev;
    static struct c3_keyapp_result out;
    while (win_wait(id, &ev, WIN_WAIT_FOREVER) > 0) {
        if (ev.type == WIN_EV_CLOSE) break;
        if (ev.type == WIN_EV_KEYAPP) {
            memset(&out, 0, sizeof(out));
            out.size = sizeof(out);
            int took = keyapp_take(id, &out);
            printf("webpw end %d take=%d account=[%s] secret=[%s] again=%d\n", ev.button, took, out.account, out.secret,
                   keyapp_take(id, &out));
        }
        if (ev.type != WIN_EV_CHAR) continue;
        if (ev.ch == 's') request(id, KEYAPP_SAVE, SITE, "sam", "hunter2");
        if (ev.ch == 'u') request(id, KEYAPP_SAVE, SITE, "sam", "hunter3");
        if (ev.ch == 'f') request(id, KEYAPP_FILL, SITE, "", "");
        if (ev.ch == 'o') request(id, KEYAPP_FILL, "http://shop.example", "", "");
        if (ev.ch == 'x') request(id, KEYAPP_FILL, "https://shop.example/login", "", "");
        if (ev.ch == 'l') {
            sleep_ms(1500);
            request(id, KEYAPP_FILL, SITE, "", "");
        }
        if (ev.ch == 't') {
            keyapp_cancel(id, request(id, KEYAPP_SAVE, SITE, "kim", "pw"));
            request(id, KEYAPP_SAVE, SITE, "kim", "pw");
        }
        if (ev.ch == 'c') {
            int r = request(id, KEYAPP_SAVE, SITE, "kim", "pw");
            sleep_ms(1000);
            printf("webpw cancel %d\n", keyapp_cancel(id, r));
        }
    }
    return 0;
}
