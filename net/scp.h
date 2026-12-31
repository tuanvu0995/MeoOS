/* Server side of scp (the classic rcp protocol that "scp -O" speaks), run by sshd for "exec scp ..." */
#pragma once
#include "kernel.h"

/* Run "scp -t <path>" or "scp -f <path...>" on a binary-safe tty, as the calling task's user.
 * Returns the exit status: 0 = everything was copied, 1 = at least one error. */
int scp_exec(struct tty *t, char *line);
