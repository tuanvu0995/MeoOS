/* Web passwords through KeyApp in the display server (include/keyapp.h, gui/keyask.c): the one request that
 * waits, and which task may show and answer it. The system calls are in proc/sys_keyask.c. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "keyapp.h"

/* Takes the moment (a fill: win_gesture_in; a save: a press in the last half minute) and keeps the request, which the server copies. Its number (above 0), or
 * -errno: EPERM not the moment, EBUSY one is already waiting. An answer nobody fetched is dropped. */
int  keyask_begin(int win, int app_pid, int uid, const struct c3_keyapp_request *req);
void keyask_cancel(int win, int request);                       /* the app's own: no event */
/* The answer for window `win` of process `app_pid`, once: 0, or -ENOENT */
int  keyask_take(int win, int app_pid, struct c3_keyapp_result *out);

/* Is (pid, serial) the "keyapp ask" of this user? If none is alive, one is to be started: returns true once,
 * and keyask_agent_started() records it. */
bool keyask_wants_agent(int uid);
void keyask_agent_started(int uid, int pid, uint32_t serial);
/* For that task: waits up to timeout_ms. 1: *out is to be shown, 0: nothing yet, -EAGAIN: not recorded yet,
 * -ECANCELED: forget everything and end, -EPERM: not the recorded task */
int  keyask_agent_request(int pid, uint32_t serial, struct c3_keyapp_request *out, uint32_t timeout_ms);
int  keyask_agent_attach(int pid, uint32_t serial, int win);
int  keyask_agent_answer(int pid, uint32_t serial, uint32_t id, const struct c3_keyapp_result *result);
bool keyask_agent_pending(int pid, uint32_t serial, uint32_t id);
void keyask_forget(int uid);            /* uid -1: any user. The agent is told to end, and killed if it does not */

/* The vault's write lock, for KeyApp's programs: freed when the task that holds it is gone */
int  keyask_lock(int pid, uint32_t serial);
void keyask_unlock(int pid, uint32_t serial);

/* For the compositor and the session, with the display server's lock held */
void keyask_window_gone(int win);
void keyask_cancel_all(void);           /* a lock, a log out, a sign-in, shutting down, a changed password */
void keyask_tick(void);                 /* once a second */

/* Given by the compositor */
void win_keyapp_event(int win, int request, int result);        /* WIN_EV_KEYAPP */
bool win_recent_press(int win, uint32_t ms);
