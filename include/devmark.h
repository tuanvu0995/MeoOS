/* devmark.h - the developer mark inside the process layer (docs/security/developer-mark.md). Who only asks about the mark
 * needs proc.h: proc_is_developer(), task_developer().
 *
 * The first part is pure and also built on the host (tests/host/devmark_test.c). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Where a program of the developer mark may lie. abs is absolute and resolved (no link, "." or "..") */
enum { DEV_PLACE_NONE,
       DEV_PLACE_ROOT,      /* under /usr or /opt: and then the file and every folder above it must be root's alone */
       DEV_PLACE_HOME };    /* under <home>/Developer */
int  devmark_place(const char *abs, const char *home);      /* home "" or "/": no Developer folder */
bool devmark_under_system(const char *abs);                 /* /system or below */

/* The first line of a script, "#!interpreter [argument]": head is the file's first len bytes. The argument is the
 * rest of the line as one word, "" if there is none. 0: it is one; 1: the file does not start with "#!"; -1: it
 * does but is not usable (no absolute interpreter, a NUL, or the line does not end within head). */
#define SHEBANG_MAX 256
int  shebang_parse(const char *head, size_t len, char interp[SHEBANG_MAX], char arg[SHEBANG_MAX]);

/* ---- kernel only (proc/devmark.c) ---- */
struct proc;
/* The user for whom the calling task may pass the mark on to a program it starts, 0: none */
uint16_t devmark_candidate(void);
/* Is the opened file fd in a place of developer programs, for this user? */
bool devmark_file(int fd, uint16_t uid);
/* The dynamic linker of a marked program: a developer program's place, or anywhere that is root's alone */
bool devmark_linker(int fd, const char *abs, uint16_t uid);
/* A "#!" line naming /bin/<name> means /usr/bin/<name> when that file exists: interp is rewritten in place. Both
 * the loader and devmark_may_start() go through it, so that they judge the same program. */
void devmark_bin_interpreter(char *interp);
/* The rule of the mark for the program being loaded into p, whose file is fd (-1: a program of the system image,
 * which never has it): p->developer is the loader's input, "who starts it may pass the mark on" */
bool devmark_decide(const struct proc *p, int fd);
/* May the marked process p start the program at the resolved path abs? 0 or -errno */
long devmark_may_start(const struct proc *p, const char *abs);
