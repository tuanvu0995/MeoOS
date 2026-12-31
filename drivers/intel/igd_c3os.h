/* What the glue (igd_c3os.c) offers the driver's command (igd_flipcmd.c) */
#pragma once
#include "igd.h"

/* The running driver with its lock held, or NULL (and no lock): the driver did not take the screen */
struct igd *igd_c3os_lock(void);
void igd_c3os_unlock(void);
/* Flips on or off, with the lock held: what include/display.h says about the display changes with it. 0 or enum
 * igd_flip_error. */
int  igd_c3os_flip(bool on);
/* Has the system's drawing asked for buffer ages? Until it does, its frames go to the visible buffer. */
bool igd_c3os_ages_used(void);
