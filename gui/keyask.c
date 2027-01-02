/* keyask.c - web passwords through KeyApp (include/keyapp.h; docs/security/keyapp-design.md, "Web passwords"). One
 * request waits at a time. The app's window is where the dialog goes; the "keyapp ask" task that the system
 * started for the user, and only that one, may read the request, put its window there and answer. That task
 * stays after an answer, holding the vault open for a few minutes (rust/c3apps/src/apps/keyask.rs).
 * State is guarded by the display server's lock. Passwords are wiped as soon as nobody may fetch them. */
#include "keyask_server.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "filepick_server.h"        /* win_gesture_in, win_filepick_attach: the same rules as the Open dialog */
#include "gui_session.h"
#include "kernel.h"
#include "ksync.h"
#include "monocypher.h"             /* crypto_wipe */
#include <string.h>

#define UNATTACHED_MS 10000         /* a dialog that is not up by then is given up */
#define ENDING_MS     1000          /* an agent told to end that has not by then is killed */
#define SAVE_PRESS_MS 30000         /* how long after the sign-in click or key a save may still be asked */
#define UNTAKEN_MS    30000         /* an answer the app has not fetched by then is wiped */

enum { IDLE, WAITING, SHOWN, ANSWERED };

static struct {
    int state, token, win, app_pid, uid;
    uint32_t since;                 /* millis() of the request; ANSWERED: of the answer */
    bool attached;
    struct c3_keyapp_request req;   /* WAITING, SHOWN */
    struct c3_keyapp_result result; /* ANSWERED */
} slot;

static struct {
    int pid, uid;                   /* pid 0: none */
    uint32_t serial, ending_at;     /* ending_at: 0, or millis() when it was told to end */
    bool starting;
    bool doomed;                    /* told to forget while it was still starting */
} agent;

static struct { int pid; uint32_t serial; } locked;

static sem_t waiting;               /* the agent sleeps here between requests */

static void clear(void)
{
    crypto_wipe(&slot, offsetof(__typeof__(slot), req));
    crypto_wipe(&slot.req, sizeof(slot.req));
    crypto_wipe(&slot.result, sizeof(slot.result));
    slot.state = IDLE;
}

/* The request ends without the dialog's answer: the app is told */
static void cancelled(void)
{
    int win = slot.win, token = slot.token;
    clear();
    win_keyapp_event(win, token, KEYAPP_CANCELLED);
    sem_post(&waiting);
}

static bool agent_alive(void) { return agent.pid && task_alive(agent.pid, agent.serial); }

static bool is_agent(int pid, uint32_t serial) { return agent.pid == pid && agent.serial == serial; }

int keyask_begin(int win, int app_pid, int uid, const struct c3_keyapp_request *req)
{
    static int tokens;
    gui_lock();
    /* the question and the vault belong to the user at the screen, so only that user's programs may ask */
    int r = uid != session_uid() ? -C3_EPERM : slot.state == WAITING || slot.state == SHOWN ? -C3_EBUSY : 0;
    /* A fill hands a password out, so it takes a fresh, unused press. A save hands nothing back and can only be
     * asked once the site has accepted the sign-in, which may be a while after the press. */
    if (!r && !(req->kind == KEYAPP_FILL ? win_gesture_in(win) : win_recent_press(win, SAVE_PRESS_MS))) r = -C3_EPERM;
    if (!r) {
        clear();
        slot.state = WAITING;
        slot.token = ++tokens > 0 ? tokens : (tokens = 1);
        slot.win = win;
        slot.app_pid = app_pid;
        slot.uid = uid;
        slot.since = millis();
        slot.req = *req;
        slot.req.id = (uint32_t)slot.token;
        r = slot.token;
        sem_post(&waiting);
    }
    gui_unlock();
    return r;
}

void keyask_cancel(int win, int request)
{
    gui_lock();
    if (slot.state != IDLE && slot.win == win && slot.token == request) {
        clear();
        sem_post(&waiting);
    }
    gui_unlock();
}

int keyask_take(int win, int app_pid, struct c3_keyapp_result *out)
{
    gui_lock();
    int r = -C3_ENOENT;
    if (slot.state == ANSWERED && slot.win == win && slot.app_pid == app_pid && session_state() == SESSION_ACTIVE) {
        *out = slot.result;
        clear();
        r = 0;
    }
    gui_unlock();
    return r;
}

bool keyask_wants_agent(int uid)
{
    gui_lock();
    bool start = !agent.starting && (!agent_alive() || agent.ending_at || agent.uid != uid);
    if (start) {
        /* one that was told to end, or is another user's, is replaced: it must not live on unwatched */
        if (agent_alive()) task_kill_serial(agent.pid, agent.serial);
        agent.pid = 0;
        agent.ending_at = 0;
        agent.starting = true;
        agent.uid = uid;
    }
    gui_unlock();
    return start;
}

void keyask_agent_started(int uid, int pid, uint32_t serial)
{
    gui_lock();
    agent.starting = false;
    if (pid > 0) {
        agent.pid = pid;
        agent.serial = serial;
        agent.uid = uid;
        if (agent.doomed) agent.ending_at = millis() | 1;
    } else if (slot.state == WAITING) cancelled();
    agent.doomed = false;
    gui_unlock();
}

int keyask_agent_request(int pid, uint32_t serial, struct c3_keyapp_request *out, uint32_t timeout_ms)
{
    for (int pass = 0; pass < 2; pass++) {
        gui_lock();
        int r = 0;
        if (agent.starting) r = -C3_EAGAIN;
        else if (!is_agent(pid, serial)) r = -C3_EPERM;
        else if (agent.ending_at || session_state() != SESSION_ACTIVE) r = -C3_ECANCELED;
        else if (slot.state == WAITING && slot.uid == agent.uid) {
            *out = slot.req;
            slot.state = SHOWN;
            r = 1;
        }
        gui_unlock();
        if (r || pass) return r;
        sem_wait_timeout(&waiting, timeout_ms);
    }
    return 0;
}

int keyask_agent_attach(int pid, uint32_t serial, int win)
{
    gui_lock();
    int r = is_agent(pid, serial) && slot.state == SHOWN ? win_filepick_attach(win, slot.win, slot.since) : -C3_EPERM;
    if (!r) slot.attached = true;
    gui_unlock();
    return r;
}

int keyask_agent_answer(int pid, uint32_t serial, uint32_t id, const struct c3_keyapp_result *result)
{
    gui_lock();
    int r = -C3_EPERM;                  /* also an answer to a request that is gone: it is dropped */
    if (is_agent(pid, serial) && !agent.ending_at && slot.state == SHOWN && (uint32_t)slot.token == id &&
        session_state() == SESSION_ACTIVE) {
        r = result->result <= KEYAPP_FAILED ? 0 : -C3_EINVAL;
        /* a password goes only to a fill, and only after its dialog stood over the app's window */
        if (!r && result->result == KEYAPP_FILLED && (slot.req.ask.kind != KEYAPP_FILL || !slot.attached)) r = -C3_EINVAL;
        if (!r) {
            slot.result = (struct c3_keyapp_result){ .size = sizeof(slot.result), .result = result->result };
            if (result->result == KEYAPP_FILLED) strlcpy(slot.result.secret, result->secret, sizeof(slot.result.secret));
            if (result->result == KEYAPP_FILLED || result->result == KEYAPP_SAVED)
                strlcpy(slot.result.account, result->account, sizeof(slot.result.account));
            crypto_wipe(&slot.req, sizeof(slot.req));
            slot.state = ANSWERED;
            slot.since = millis();
            win_keyapp_event(slot.win, slot.token, (int)result->result);
            if (result->result != KEYAPP_SAVED && result->result != KEYAPP_FILLED) clear();     /* nothing to fetch */
        }
    }
    gui_unlock();
    return r;
}

bool keyask_agent_pending(int pid, uint32_t serial, uint32_t id)
{
    gui_lock();
    bool r = is_agent(pid, serial) && !agent.ending_at && slot.state == SHOWN && (uint32_t)slot.token == id;
    gui_unlock();
    return r;
}

void keyask_forget(int uid)
{
    gui_lock();
    if (agent.starting && (uid < 0 || agent.uid == uid)) agent.doomed = true;
    if (agent.pid && !agent.ending_at && (uid < 0 || agent.uid == uid)) {
        agent.ending_at = millis() | 1;
        if (slot.state == SHOWN) cancelled();
        sem_post(&waiting);
    }
    gui_unlock();
}

int keyask_lock(int pid, uint32_t serial)
{
    gui_lock();
    int r = locked.pid && task_alive(locked.pid, locked.serial) && !(locked.pid == pid && locked.serial == serial)
                ? -C3_EBUSY : 0;
    if (!r) {
        locked.pid = pid;
        locked.serial = serial;
    }
    gui_unlock();
    return r;
}

void keyask_unlock(int pid, uint32_t serial)
{
    gui_lock();
    if (locked.pid == pid && locked.serial == serial) locked.pid = 0;
    gui_unlock();
}

void keyask_window_gone(int win)
{
    if (slot.state != IDLE && slot.win == win) {
        clear();
        sem_post(&waiting);
    }
}

void keyask_cancel_all(void)
{
    gui_lock();
    if (slot.state == WAITING || slot.state == SHOWN) cancelled();
    else clear();
    keyask_forget(-1);
    gui_unlock();
}

void keyask_tick(void)
{
    if (agent.pid && agent.ending_at && millis() - agent.ending_at > ENDING_MS) {
        task_kill_serial(agent.pid, agent.serial);
        agent.pid = 0;
    }
    if ((slot.state == WAITING || slot.state == SHOWN) &&
        ((!agent.starting && !agent_alive()) || (!slot.attached && millis() - slot.since > UNATTACHED_MS)))
        cancelled();
    if (slot.state == ANSWERED && millis() - slot.since > UNTAKEN_MS) clear();
}
