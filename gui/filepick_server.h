/* The Open dialog of sandboxed apps in the display server (include/filepick.h): the requests and their answers.
 * The system calls are in proc/sys_filepick.c. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "filepick.h"
#include "proc.h"

/* One request, as the system call checked it */
struct filepick_req {
    int      win, uid;
    uint32_t kind;
    char     endings[C3_FILE_PICK_ENDINGS], app[C3_FILE_PICK_APP], name[C3_FILE_PICK_NAME];
};

/* What the chooser answered: an open file, or for Save the path (kmalloc) */
struct filepick_answer {
    struct pfd file;
    char      *path;
    bool       replace;
};

/* Takes the moment (win_gesture_in) and keeps the request. Its number (above 0), or -errno: EPERM
 * not the moment, EBUSY a dialog is already waiting. An answer the window had not fetched is dropped. */
int  filepick_begin(const struct filepick_req *req);
void filepick_started(int token, int pid, uint32_t serial);     /* the chooser; pid <= 0: it did not start */
void filepick_cancel(int win, int request);                     /* the app's own: no event */
/* The answer of the window `win`, which the caller owns: 0 and *out (the caller's now), or -ENOENT */
int  filepick_take(int win, struct filepick_answer *out);
/* For the chooser task (pid, serial): -EPERM when no request waits for it, -EAGAIN while it is not recorded */
int  filepick_info(int pid, uint32_t serial, struct c3_file_pick_info *out);
int  filepick_attach(int pid, uint32_t serial, int win);
/* answer: one reference of the chosen open file, or the path to save at, as the request asked; the server's on 0.
 * NULL: cancelled */
int  filepick_answer(int pid, uint32_t serial, const struct filepick_answer *answer);

/* For the compositor, with the display server's lock held */
void filepick_window_gone(int win);     /* a window goes: its request ends, and its chooser with it */
void filepick_cancel_all(void);         /* a lock, a log out, a sign-in, shutting down */
void filepick_tick(void);               /* once a second: a chooser that died without an answer */

/* Given by the compositor, each taking the lock itself */
bool win_gesture_in(int win);       /* win_handoff_gesture(), for this window of the caller, which is no dialog */
/* win: the caller's. since: millis() of the request; refused when too old, or when the user has pressed a key or a
 * button or another window has had the focus since. 0 or -errno */
int  win_filepick_attach(int win, int base, uint32_t since);
void win_filepick_event(int win, int request, bool chosen);     /* WIN_EV_FILE_PICKED */
