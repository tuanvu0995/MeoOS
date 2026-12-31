/* The history of an interactive session: kept in memory, and saved for its user in $HOME/.sh_history so that
 * the next session has it (history.c). Used by shell.c and complete.c only. */
#pragma once
#include "shell.h"                    /* CMDLINE_MAX */
#include "kernel.h"

#define HISTORY_FILE    ".sh_history"
#define HISTORY_LINES   200             /* lines kept in memory */
#define HISTORY_BYTES   8192            /* and their bytes together, NULs included */
#define HISTORY_LIMIT   16384           /* bytes of the file: above, it is cut down to what a session loads */

/* Inside struct shell, and wiped with it at logout */
struct history {
    char buf[HISTORY_BYTES];            /* the lines one after the other, oldest first, each with its NUL */
    int  len, count;
    char out[CMDLINE_MAX + 2];          /* the line being appended to the file (not on the shell's stack) */
};

void history_load(struct history *h, const char *home);
/* A line that was typed and is about to run. A line that starts with a blank is not recorded anywhere, nor is
 * one that repeats the line before it. A disk that cannot be written leaves the line in memory only. */
void history_record(struct history *h, const char *line, const char *home);
void history_clear(struct history *h, const char *home);        /* memory and file */
const char *history_get(const struct history *h, int i);        /* 0 = oldest; i < h->count */
