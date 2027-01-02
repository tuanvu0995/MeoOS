/* filepick.c - the Open dialog of sandboxed apps (include/filepick.h; docs/security/sandbox-design.md, "A file the user
 * picks"). The display server keeps the request, starts nothing itself and reads no file: it remembers which task
 * may answer, holds the descriptor that task gave until the app fetches it, and ends the request when the window,
 * the chooser or the session does. All state is guarded by the display server's lock. */
#include "filepick_server.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "gui_session.h"
#include "kernel.h"
#include <string.h>

#define SLOTS 4             /* one dialog that waits, and answers that were not fetched yet */
#define UNATTACHED_MS 10000 /* a chooser that has not put up its window by then is ended */

struct slot {
    int token;                  /* 0: free */
    bool answered;              /* then `answer` waits to be taken */
    bool attached;              /* the chooser's window stands over the app's */
    uint32_t since;             /* millis() of the request */
    struct filepick_req req;
    int chooser;                /* 0: being started */
    uint32_t serial;
    struct filepick_answer answer;
};
static struct slot slots[SLOTS];
static int tokens;

static void release(struct slot *s)
{
    if (s->answer.file.ops && s->answer.file.ops->close) s->answer.file.ops->close(s->answer.file.obj);
    kfree(s->answer.path);
    s->answer = (struct filepick_answer){ 0 };
    s->token = 0;
}

static void end_chooser(struct slot *s)
{
    if (!s->answered && s->chooser) task_kill_serial(s->chooser, s->serial);
}

/* The request is over without a file: the app is told, and a chooser that is still there ends */
static void cancelled(struct slot *s)
{
    int win = s->req.win, token = s->token;
    end_chooser(s);
    release(s);
    win_filepick_event(win, token, false);
}

static struct slot *of_window(int win)
{
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->token && s->req.win == win) return s;
    return NULL;
}

static struct slot *of_token(int token)
{
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->token == token) return s;
    return NULL;
}

/* The waiting request this task answers. NULL with *early set: one is being started, and may be this task's */
static struct slot *of_chooser(int pid, uint32_t serial, bool *early)
{
    *early = false;
    for (struct slot *s = slots; s < slots + SLOTS; s++) {
        if (!s->token || s->answered) continue;
        if (!s->chooser) *early = true;
        else if (s->chooser == pid && s->serial == serial) return s;
    }
    return NULL;
}

int filepick_begin(const struct filepick_req *req)
{
    gui_lock();
    struct slot *free = NULL;
    int r = 0;
    struct slot *oldest = &slots[0];
    for (struct slot *s = slots; s < slots + SLOTS; s++) {
        if (s->token && !s->answered) r = -C3_EBUSY;            /* one dialog at a time */
        else if (!s->token) free = s;
        if (s->token < oldest->token) oldest = s;
    }
    if (!r && !win_gesture_in(req->win)) r = -C3_EPERM;
    if (!r) {
        struct slot *old = of_window(req->win);                 /* an answer it never fetched */
        if (old) { release(old); free = old; }
        if (!free) { free = oldest; release(free); }            /* the oldest answers give way */
        *free = (struct slot){ .token = ++tokens > 0 ? tokens : (tokens = 1), .req = *req, .since = millis() };
        r = free->token;
    }
    gui_unlock();
    return r;
}

void filepick_started(int token, int pid, uint32_t serial)
{
    gui_lock();
    struct slot *s = of_token(token);
    if (s && pid > 0) {
        s->chooser = pid;
        s->serial = serial;
    } else if (s) release(s);                                   /* the call that asked says so */
    else if (pid > 0) task_kill_serial(pid, serial);            /* cancelled while it was being started */
    gui_unlock();
}

void filepick_cancel(int win, int request)
{
    gui_lock();
    struct slot *s = of_window(win);
    if (s && s->token == request) { end_chooser(s); release(s); }
    gui_unlock();
}

int filepick_take(int win, struct filepick_answer *out)
{
    gui_lock();
    struct slot *s = of_window(win);
    int r = -C3_ENOENT;
    if (s && s->answered && session_state() == SESSION_ACTIVE) {
        *out = s->answer;
        s->answer = (struct filepick_answer){ 0 };
        release(s);
        r = 0;
    }
    gui_unlock();
    return r;
}

int filepick_info(int pid, uint32_t serial, struct c3_file_pick_info *out)
{
    gui_lock();
    bool early;
    const struct slot *s = of_chooser(pid, serial, &early);
    int r = s ? 0 : early ? -C3_EAGAIN : -C3_EPERM;
    if (s) {
        out->kind = s->req.kind;
        memcpy(out->endings, s->req.endings, sizeof(out->endings));
        memcpy(out->app, s->req.app, sizeof(out->app));
        memcpy(out->name, s->req.name, sizeof(out->name));
    }
    gui_unlock();
    return r;
}

int filepick_attach(int pid, uint32_t serial, int win)
{
    gui_lock();
    bool early;
    struct slot *s = of_chooser(pid, serial, &early);
    int r = s ? win_filepick_attach(win, s->req.win, s->since) : -C3_EPERM;
    if (s && !r) s->attached = true;
    gui_unlock();
    return r;
}

int filepick_answer(int pid, uint32_t serial, const struct filepick_answer *answer)
{
    gui_lock();
    bool early;
    struct slot *s = of_chooser(pid, serial, &early);
    int r = !s || session_state() != SESSION_ACTIVE ? -C3_EPERM : 0;
    if (!r && answer && !answer->path != (s->req.kind != C3_PICK_SAVE)) r = -C3_EINVAL;
    if (!r && answer) {
        s->answer = *answer;
        s->answered = true;
        win_filepick_event(s->req.win, s->token, true);
    } else if (!r) {
        int win = s->req.win, token = s->token;
        release(s);                                             /* the chooser ends by itself */
        win_filepick_event(win, token, false);
    }
    gui_unlock();
    return r;
}

void filepick_window_gone(int win)
{
    struct slot *s = of_window(win);
    if (s) { end_chooser(s); release(s); }
}

void filepick_cancel_all(void)
{
    gui_lock();
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->token) cancelled(s);
    gui_unlock();
}

void filepick_tick(void)
{
    for (struct slot *s = slots; s < slots + SLOTS; s++)
        if (s->token && !s->answered && s->chooser &&
            (!task_alive(s->chooser, s->serial) || (!s->attached && millis() - s->since > UNATTACHED_MS)))
            cancelled(s);
}
