/* pty.h - pseudo-terminals: run a shell session whose terminal is a program instead of the serial port.
 *
 * A pty is a pair. The slave end is an ordinary struct tty: the shell and the commands it starts read
 * keys from it and write their output to it, exactly as they do on the console or over SSH. The master
 * end belongs to the terminal program (the Terminal app): what the session writes is read with
 * pty_read(), what the user types is sent with pty_write().
 *
 *     int h = pty_open();                          // handle, or -1
 *     pty_set_winsize(h, 80, 24);
 *     pty_spawn(h, NULL);                          // an interactive shell on the slave end
 *     n = pty_read(h, buf, sizeof(buf), 50);       // > 0 bytes, 0 = nothing yet, -1 = the session ended
 *     pty_write(h, "ls\r", 3);
 *     pty_close(h);                                // hang up: ends the session and frees the pty
 *
 * The pty dies with its owner: when the task that opened it ends without closing it, the session is
 * hung up and the pty is released. See docs/system/pty-design.md. */
#pragma once
#include "kernel.h"

#define PTY_MAX       4         /* ptys that can be open at the same time */
#define PTY_OUT_SIZE  4096      /* session -> terminal ring (the session blocks when it is full) */
#define PTY_IN_SIZE   256       /* terminal -> session ring (keys) */

/* ---- master end ---- */
int  pty_open(void);                                            /* handle >= 0, or -1 (none free, no memory) */
void pty_close(int h);                                          /* hang up the session and free the pty */
int  pty_read(int h, void *buf, int n, uint32_t timeout_ms);    /* bytes read; 0 = timeout; -1 = session ended
                                                                   and all its output was read, or bad handle */
int  pty_write(int h, const void *buf, int n);                  /* bytes accepted (never blocks); -1 = bad handle */
int  pty_set_winsize(int h, int cols, int rows);                /* 0, or -1 */
int  pty_get_winsize(int h, int *cols, int *rows);              /* 0, or -1 */
/* Start the session on the slave end: an interactive login shell when line is NULL or empty, otherwise
 * that one command line. It runs with the caller's user. Returns its PID, or -1 (one session per pty). */
int  pty_spawn(int h, const char *line);
/* Before pty_spawn(): may an interactive shell of this pty take the developer mark? Only when a system program
 * that is not restricted asks for the session, which is the one a person types at. No otherwise. */
void pty_developer(int h, bool allow);
/* pty_spawn(h, NULL) with the shell starting in the folder dir (an absolute path) instead of the home folder,
 * after /etc/profile. The folder is only ever a path, never read as part of a command. A dir that is NULL, too
 * long or that the user cannot enter starts the shell in home. A program's relative path counts from its
 * working directory; a kernel caller's starts in home. */
int  pty_spawn_in(int h, const char *dir);

/* ---- slave end ---- */
unsigned pty_poll(int h);                                       /* master end: POLL* bits (poll.h) */
struct tty *pty_slave(int h);                                   /* NULL for a bad handle */
/* The size of the terminal behind t, for full-screen programs: t may be the tty of a command that a shell
 * runs on a pty (the shell's own ttys in front of it are looked through). False when there is no pty behind
 * it (serial console, SSH, a pipe): such programs then keep asking the terminal itself (ESC [ 6 n). */
bool tty_winsize(struct tty *t, int *cols, int *rows);
