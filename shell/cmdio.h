/* Helpers shared by the shell commands: option parsing, error messages, block input and buffered output.
 * The text tools (cat, grep, sort, wc, ...) all read and write through these, so they move data a block
 * at a time and never allocate per line. */
#pragma once
#include "kernel.h"
#include "shell.h"
#include "vfs.h"

#define USAGE (-2)              /* a command returns this to make the shell print its usage line */
#define ST_INTR 130             /* exit status after Ctrl-C */
#define WALK_DEPTH 10           /* directory levels a recursive command follows (each keeps one directory open) */

/* Block size of file and pipe I/O: large, so the filesystem reads whole disk blocks straight into the
 * buffer. A line longer than a block is handled in pieces. */
#ifndef CMD_IOBUF
#define CMD_IOBUF 32768
#endif

/* ---- messages (they go to the error stream of the tty: the terminal, or the file given with "2>") ---- */
void cmd_err(struct tty *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  cmd_perr(struct tty *t, const char *cmd, const char *path, int err);      /* "cmd: path: reason"; returns 1 */

/* ---- paths (shell/path.c) ----
 * As a program's: symbolic links are followed and ".." behind one is the real parent. out: VPATH_MAX bytes. */
int sh_path(const char *path, bool follow, char *out);  /* follow: the last name too; it need not exist */
int sh_path_own(const char *path, char *out);           /* the name itself, to remove or move it */
int sh_stat(const char *path, struct vstat *st);        /* what the path leads to */
int sh_lstat(const char *path, struct vstat *st);       /* the last name itself */
int sh_open(const char *path, int flags);
int sh_opendir(const char *path);

/* ---- options ----
 * spec lists the option letters; a ':' after a letter means it takes a value ("-n 5" or "-n5").
 * Bit i of *flags is set when the i-th letter of spec (not counting ':') was given and vals[i] gets its value.
 * Returns the index of the first operand, or -1 for an unknown option or a missing value (after a message). */
int cmd_getopt(struct tty *t, int argc, char **argv, const char *spec, uint32_t *flags, const char **vals);

/* ---- byte search ---- */
void *cmd_memchr(const void *s, int c, size_t n);
bool  cmd_interrupted(struct tty *t);          /* Ctrl-C was typed on the terminal behind t */

/* ---- input: a file, or the piped / redirected standard input ---- */
struct cin {
    struct tty *t;
    int   fd;                   /* -1: standard input */
    char *buf;                  /* cap + 1 bytes */
    int   cap, n, pos;
    bool  eof, intr, own;
    bool  partial;              /* the line just returned was cut: it is longer than the buffer */
};
int   cin_open(struct cin *in, struct tty *t, const char *cmd, const char *path);  /* path NULL or "-": stdin; 0 or -1 */
int   cin_read(struct cin *in, void *buf, int n);       /* raw read past the buffer; 0 at the end */
int   cin_fill(struct cin *in);                         /* keep the unread bytes, read more; bytes now unread */
char *cin_line(struct cin *in, int *len);               /* next line, NUL-terminated in place, without its newline; NULL at the end */
void  cin_close(struct cin *in);

/* ---- output ---- */
struct cout {
    struct tty *t;
    char *buf;
    int   cap, n;
    bool  dead;                 /* nobody reads the output any more, or Ctrl-C: stop producing */
};
void cout_open(struct cout *o, struct tty *t);
void cout_write(struct cout *o, const char *s, int n);
void cout_puts(struct cout *o, const char *s);
void cout_printf(struct cout *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void cout_flush(struct cout *o);
void cout_close(struct cout *o);                        /* flush and free */
static inline void cout_putc(struct cout *o, char c)
{
    if (o->n >= o->cap) cout_flush(o);
    if (o->cap) o->buf[o->n++] = c; else cout_write(o, &c, 1);
}

/* ---- small things several commands need ---- */
const char *path_basename(const char *path);
bool cmd_parse_long(const char *s, long *out);
