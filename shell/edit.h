/* The line editor's helpers: colouring (highlight.c), suggestions and completion (complete.c) and the drawing
 * of a coloured line (view.c). Used by the editor in shell.c only. */
#pragma once
#include "sh.h"
#include "vfs.h"
#include "history.h"

/* What a byte of the shown line is; view.c maps each to an ANSI colour */
enum hl { HL_PLAIN, HL_CMD, HL_UNKNOWN, HL_STRING, HL_OPERATOR, HL_VARIABLE, HL_PATH, HL_COMMENT, HL_HINT };

/* Sent after a row was filled: a blank wraps to the next row, CR goes back to its start */
#define WRAP " \r"

#define VIEW_MAX   (2 * LINE_MAX)   /* bytes: the line and the suggestion behind it */
#define DIR_BYTES  2048             /* bytes of names kept of one directory */
#define DIR_SCAN   512              /* directory entries looked at, at most */
#define APPS_BYTES 512              /* bytes of names kept of the installed apps */
#define STAT_SLOTS 6                /* remembered answers to "does this path exist" */
#define SEEN_PATH_MAX 256           /* a longer path is asked about every time: six of full length are 6 KB */

/* The names of one directory, read once: "kind name\0" one after the other; kind 'd' or 'f' */
struct names {
    char *buf;
    int  max, len;
    bool loaded, partial;           /* partial: not every name fitted */
};

/* The word that ends where a scan ends (empty when it ends in a blank or an operator) */
struct word {
    bool command;                   /* it stands where a command does */
    bool redirect;                  /* it is the file of a redirection */
    bool literal;                   /* no variables, substitutions or wildcards in it: value is what it says */
    bool dangling;                  /* ends in a lone backslash or an unfinished expansion */
    char quote;                     /* the quote that is still open: 0, ' or " */
    char cmd[24];                   /* the command it is an argument of */
    char value[LINE_MAX];           /* without quotes and backslashes */
};

/* Per session, inside struct shell: it is wiped with it at logout */
struct assist {
    char dir[VPATH_MAX];            /* the directory in `files` */
    struct names files, apps;
    char files_buf[DIR_BYTES], apps_buf[APPS_BYTES];
    struct { char path[SEEN_PATH_MAX]; bool exists; } seen[STAT_SLOTS];
    int  next_seen;
    char hint[LINE_MAX];            /* what would be appended to the line */
    bool hint_shown;                /* the hint is on the screen and belongs to the line as it is */
    char text[VIEW_MAX];            /* what is on the screen behind the prompt */
    uint8_t cls[VIEW_MAX];
    int  shown;                     /* bytes of text[] */
    char next[VIEW_MAX + 4];        /* what should be there (view.c; here to keep it off the stack) */
    uint8_t next_cls[VIEW_MAX];
    char add[LINE_MAX];             /* what Tab inserts (here to keep it off the stack) */
    struct word word;               /* of the scan at hand: it holds a whole line, too much for the stack */
    char name[VNAME_MAX], common[VNAME_MAX], last[VNAME_MAX];   /* completion, likewise */
    int  builtins, programs;        /* how many names the command tables and the system image have */
};

/* complete.c */
void assist_reset(struct assist *a);                                    /* new prompt: forget what was looked up */
int  assist_command(struct assist *a, const char *name);                /* 2 a command, 1 starts one, 0 neither */
bool assist_exists(struct assist *a, const char *path, const char *home);
void assist_hint(struct assist *a, const char *line, int len, const struct history *hist, const char *home);
/* Tab: what to insert at the end of line[0..pos) into out (may be empty). With list set, and nothing to insert,
 * the choices are written to t instead, in columns for a terminal of that width; true if that happened. */
bool assist_complete(struct assist *a, struct tty *t, const char *line, int pos, const char *home, int width,
                     bool list, char *out, int max);

/* highlight.c: colour line[0..len) into cls (may be NULL) and describe the word at its end. `typing` is true
 * while the cursor is at the end: a command name that is not finished is then not marked as unknown. */
void hl_scan(struct assist *a, const char *line, int len, const char *home, bool typing, uint8_t *cls,
             struct word *w);

/* view.c: bring the screen behind the prompt up to date, writing only what changed. row and col are the cursor,
 * counted from the start of the prompt; start_row and start_col where the prompt ends. */
struct view_at { int row, col, start_row, start_col, width; };
void view_draw(struct assist *a, struct tty *t, struct view_at *at, const char *line, int len, int cursor,
               const char *home, bool hint);
void view_lay(const char *s, int n, int width, int *row, int *col);     /* shell.c: where the cursor gets to */
