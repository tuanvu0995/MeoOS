/* A question only somebody at the machine can answer (docs/kernel/kexec.md, "The question on the screen"). The kernel
 * shows it over whatever is on the screen and takes the answer from the keyboard drivers alone: injected input,
 * SSH and the serial console do not reach it, and neither does a key that was pressed before the question
 * was there. Code: kernel/confirm.c. A dialog of the desktop may take over the drawing later. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum confirm_result {
    CONFIRM_ACCEPT,             /* Y */
    CONFIRM_CANCEL,             /* any other key */
    CONFIRM_TIMEOUT,            /* nobody answered in time */
    CONFIRM_UNABLE,             /* nobody can be asked: no keyboard, no screen, or another question is up */
};

/* Ask and wait, in task context, for at most timeout_ms. A kill of the calling task, or abandoned() returning
 * true (NULL: never), cancels: whoever wanted the answer is gone. The caller still returns and can clean up; a
 * caller that holds things of its own wraps the call in task_nokill_enter()/leave(). The lines are shown under the title, top to bottom;
 * "Press Y to continue, any other key to cancel." and the time left are added below them. A key counts once no
 * key has been down for a second: the line below says when. */
enum confirm_result confirm_ask(const char *title, const char *const *lines, int nlines, uint32_t timeout_ms,
                                bool (*abandoned)(void *arg), void *arg);

/* The desktop's drawing of the question (gui/confirm_dialog.c), where one is running and not locked; without it,
 * or when no frame with the dialog appears, the splash asks. It draws only. show: false if it cannot; drawn:
 * a frame with it has been composed. */
__attribute__((weak)) bool gui_confirm_show(const char *title, const char *const *lines, int nlines,
                                            uint32_t seconds_left, bool ready);
__attribute__((weak)) bool gui_confirm_drawn(void);
__attribute__((weak)) void gui_confirm_close(void);
