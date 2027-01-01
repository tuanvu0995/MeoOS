/* Internal interface of the shell language (shell/sh_*.c and shell/shell.c). Not for other code: see shell.h */
#pragma once
#include "kernel.h"
#include "shell.h"
#include "users.h"

#define LINE_MAX      CMDLINE_MAX /* one typed line, including the terminating NUL */
#define ACC_MAX       (LINE_MAX + 1024)     /* a multi-line command typed at the prompt (if ... fi) */
#define ARGV_MAX      128       /* words of one pipeline, after wildcards are expanded */
#define POOL_MAX      4096      /* characters of the expanded words of one pipeline */
#define MAX_STAGES    8         /* a | b | c | ... */
#define MAX_FRAMES    6         /* nesting depth of if/while/for */
#define MAX_VARS      24
#define PATH_DEFAULT  "/system/apps"    /* $PATH until it is set: what the program loader gives (proc/exec.c) */
#define VAR_NAME_MAX  64         /* tools take settings in long names (CLAUDE_CODE_...) */
#define VAR_VAL_MAX   256       /* any file name fits */
#define MAX_PARAMS    9         /* $1..$9 */
#define PARAM_BUF     (VPATH_MAX + 160)
#define FOR_BUF       (VPATH_MAX + 120)     /* the words of a "for" list */
#define SCRIPT_MAX    8192      /* largest script file */
#define MAX_SRC_DEPTH 6         /* nested "sh file" / ". file" / $(command) */
#define SUBST_MAX     2048      /* output of one $(command) */
#define GLOB_DEPTH    6         /* path components with wildcards in one word */

struct var {
    char name[VAR_NAME_MAX];
    bool exported;              /* handed to the programs this shell starts */
    char val[VAR_VAL_MAX];
};

/* State shared by everything that runs in one shell: variables, last status, flags */
struct session {
    struct tty *t;
    struct user user;
    struct var vars[MAX_VARS];
    int  status;                /* $? */
    int  depth;                 /* nesting of scripts */
    bool interactive;           /* a person types at t: Ctrl-C is looked for while loops run */
    bool intr;                  /* Ctrl-C: unwind everything */
    bool exiting;               /* "exit" was run */
    struct shell *sh;           /* the interactive session behind it (history), or NULL */
};

enum { F_IF, F_WHILE, F_FOR };
enum { S_COND, S_THEN, S_ELSE, S_BODY, S_HEAD };

struct frame {
    uint8_t kind, st;
    bool live;                  /* the enclosing code runs */
    bool on;                    /* the current branch runs */
    bool halt;                  /* break or continue was run: skip to the end of the loop */
    bool brk;
    bool taken;                 /* if: a branch already ran */
    bool invert;                /* until */
    uint8_t nitems, idx;        /* for: words, next word */
    uint16_t pos;               /* for: its offset in items */
    uint8_t status;             /* loop: $? after the last run of the body, 0 before the first */
    const char *start;          /* loop: where to jump back to */
    char var[VAR_NAME_MAX];
    char items[FOR_BUF];
};

struct stage_def { int first, argc; };

/* One run of a piece of script text */
struct interp {
    struct session *ss;
    bool dry;                   /* only check the syntax */
    bool more;                  /* dry run: the text ends inside a block or a quote */
    bool open;                  /* scan_word hit the end inside a quote */
    bool bad;                   /* a syntax error was reported */
    int  nfr;
    struct frame fr[MAX_FRAMES];
    char *pp[MAX_PARAMS];       /* $1.. */
    int  npp;
    char ppbuf[PARAM_BUF];
    const char *name0;          /* $0 */
    char pool[POOL_MAX];        /* expanded words of the pipeline being run */
    int  plen;
    char *argv[ARGV_MAX];
    bool wassign[ARGV_MAX];     /* the word looked like NAME=value */
    int  argc;
    struct stage_def stage[MAX_STAGES];
    int  nstage;
    const char *out;            /* "> file" of the last stage */
    bool append;
    const char *in;             /* "< file" of the first stage */
    const char *errf;           /* "2> file" */
    bool err_append;            /* "2>> file" */
    bool err_to_out;            /* "2>&1" */
    bool out_to_err;            /* ">&2" */
    char tmp[72];
};

/* sh_interp.c */
int  sh_exec_text(struct session *ss, const char *text, const char *name0, int argc, char **params);
int  sh_syntax_check(struct session *ss, const char *text);    /* 0 ok, 1 incomplete (needs more lines), 2 error */
int  sh_exec_argv(struct interp *ip, struct tty *t, int argc, char **argv, bool in_pipe);
uint32_t sh_stage_stack(const char *word);      /* kernel stack of the pipeline stage that runs this command */
void sh_session_init(struct session *ss, struct tty *t, bool interactive);
int  sh_source_file(struct session *ss, const char *path);     /* "." in the session of the caller */
void sh_message(struct tty *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  sh_spawn_job(struct session *ss, const char *line, int len, struct tty *t);   /* cmd & */

/* sh_pipe.c */
int  sh_run_pipeline(struct interp *ip, struct tty *out, struct tty *in);    /* in: input of the first stage, or NULL */
/* One command in a task of its own, ended after limit_ms (0: no limit): the status, 124 when it was ended */
int  sh_run_timed(struct interp *ip, struct tty *out, struct tty *in, int argc, char **argv, uint32_t limit_ms);

/* The words the interpreter handles itself (builtins, then keywords); NULL after the last */
const char *sh_word_at(int n);

/* shell.c */
void sh_print_history(struct session *ss, struct tty *t);
void sh_clear_history(struct session *ss);               /* "history -c": the session's and the saved one */
