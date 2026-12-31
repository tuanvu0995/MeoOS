/* Buffers for paths. A path may have VPATH_MAX bytes, which is too much for a kernel stack (most have 8 or
 * 16 KB and a call chain may hold several paths), so kernel code takes them from here (kernel/pathbuf.c). */
#pragma once
#include "vfs.h"

/* A buffer of VPATH_MAX bytes, or NULL without memory. It belongs to the caller as kmalloc() memory does, so it
 * is taken back with a task that dies holding it. path_buf_put(NULL) does nothing. */
char *path_buf_get(void);
void  path_buf_put(char *buf);

static inline void path_buf_release(char **buf) { path_buf_put(*buf); }

/* PATH_BUF(name) declares name as such a buffer and gives it back when name goes out of scope. Check it for
 * NULL. It is a pointer: sizeof(name) is not its size, use VPATH_MAX. */
#define PATH_BUF(name) char *name __attribute__((cleanup(path_buf_release))) = path_buf_get()
