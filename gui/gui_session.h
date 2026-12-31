/* The private interface between the display server (compositor.c) and the session code (session.c). */
#pragma once
#include "c3os.h"
#include "gfx.h"
#include "session.h"

/* ---- provided by compositor.c ---- */
void gui_lock(void);                    /* the display server's lock (recursive); session state lives under it */
void gui_unlock(void);
void gui_redraw(void);
void gui_shield_changed(bool up);       /* drop popups, drags and held keys; tell the focused window */
void gui_close_all(void);               /* ask every window to close (WIN_EV_CLOSE) */
void gui_session_event(int state);      /* tell every window that the screen was locked or unlocked (WIN_EV_SESSION) */
int  gui_window_count(void);
/* Hold off the idle lock for window `id`, which task `me` or a direct child of it must own. 0, or -1. */
int  gui_idle_inhibit(int id, bool on, int me);
bool gui_idle_inhibited(void);          /* does a window that is on screen hold it off? */
void gui_kill_owners(void);             /* end the tasks that still own a window; close it if the task is essential */
void gui_clip_clear(void);              /* wipe the clipboard */

bool gui_lock_within(uint32_t ms);      /* gui_lock(), or false after ms */
bool confirm_dialog_up(void);           /* confirm_dialog.c: a question of the system is on screen */
void confirm_dialog_draw(struct gfx_surface *s);
bool gui_trusted_prompt_showing(void);  /* the screen is dimmed under a prompt of the system */
uint32_t gui_accent_line(void);         /* the accent as the line around the active window */
const char *gui_net_label(void);        /* the network block of a bar: the interface that is up, or "no net" */
void gui_modal_closed(void);            /* keys are ignored for a moment: they were meant for the dialog */
void gui_modal_opened(void);            /* a dialog went up: drop popups, drags and held keys, redraw */

/* ---- the administrator dialog (admin.c); call with the lock held unless noted ---- */
bool admin_dialog_up(void);             /* true: the dialog is drawn and gets all input */
void admin_draw(struct gfx_surface *s);
void admin_key(uint32_t key, uint32_t ch, unsigned mods);
void admin_click(int x, int y);
bool admin_tick(void);                  /* once a second; true = redraw */
void admin_session_changed(void);       /* lock, log out, sign in: close the dialog, forget every grant */
void admin_job(void);                   /* check what was typed: in the "session" task, without the lock */
int  utf8_put(char *out, uint32_t cp);  /* code point to 1-4 bytes of UTF-8, returns how many */

/* ---- the first-start screen (setup.c); call with the lock held unless noted ---- */
void setup_reset(void);
void setup_look(void);                  /* without the lock: does this disk need root's password too? */
void setup_draw(struct gfx_surface *s);
void setup_key(uint32_t key, uint32_t ch, unsigned mods);
void setup_click(int x, int y);
void setup_wheel(int lines);            /* lines > 0: down the list */
bool setup_tick(void);                  /* once a second: true when the step shown changes by itself */
bool setup_job(struct user *out, char password[USER_PASSWORD_MAX + 1]);    /* "session" task, without the lock */

/* ---- provided by session.c ---- */
void session_post_admin(void);           /* run admin_job() in the session task */
void session_post_setup(void);           /* run setup_job() in the session task, then sign the account in */
void session_init(void);                /* called once by the display server when the screen is ready */
bool session_shield(void);              /* true: draw only the shield and give it all input */
bool session_tick(void);                /* once a second while the shield is up; true = redraw */
void session_input_seen(void);          /* a device event of a person, never an injected one */
void session_idle_tick(void);           /* once a second while the desktop shows: locks after the idle time */
void session_draw(struct gfx_surface *s, int mx, int my, bool caps);      /* over the desktop color */
void session_key(uint32_t key, uint32_t ch, unsigned mods);     /* a key press (WK_* or a typed character) */
bool session_wheel(int value);                                  /* the wheel: true when the screen changed */
void session_click(int x, int y);                               /* left button pressed */
void session_release(int x, int y);                             /* left button released */
bool session_hover(int x, int y);                               /* pointer moved; true = redraw */
/* Start a program of the session: its pid, and *serial (NULL: not wanted), or a negative error */
#ifdef C3_TESTS
void win_test_lock_after_frame(void);     /* gui/compositor.c; tools/session-test-hooks.c calls it */
#endif
int  session_spawn(const char *line, const char *name, bool as_user, uint32_t *serial);
void session_desktop_gone(void);        /* call with the lock held: the bottom window is gone */
bool session_system_app(const char *name);      /* a program of the system image, safe to start by this name alone */
