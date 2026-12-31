/* fsnotify.h - being told about changes to files and folders (fs/fsnotify.c), for inotify. The VFS reports what it
 * has done; who watches reads events in Linux's layout from a bounded queue.
 *
 * A watch is on a path, and moves with it when the path is renamed. Nothing here can fail a file operation: an
 * event that does not fit its queue is dropped and the queue says so (IN_Q_OVERFLOW). While nobody watches, a
 * report costs one load. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FSN_INSTANCES   8           /* in the system */
#define FSN_WATCHES     64          /* in the system */
#define FSN_QUEUE       4096        /* bytes of events an instance holds */

/* Linux's IN_* */
#define FSN_MODIFY          0x00000002u
#define FSN_ATTRIB          0x00000004u
#define FSN_CLOSE_WRITE     0x00000008u
#define FSN_MOVED_FROM      0x00000040u
#define FSN_MOVED_TO        0x00000080u
#define FSN_CREATE          0x00000100u
#define FSN_DELETE          0x00000200u
#define FSN_DELETE_SELF     0x00000400u
#define FSN_MOVE_SELF       0x00000800u
#define FSN_Q_OVERFLOW      0x00004000u
#define FSN_IGNORED         0x00008000u
#define FSN_ISDIR           0x40000000u

extern volatile int fsn_watches;    /* 0: the reports below may be skipped */

int   fsn_open(void);                                   /* an instance, or -EMFILE */
void  fsn_close(int instance);
/* The caller has checked that the watcher may read `path`. A watch descriptor, the same for a path the instance
 * watches already (its mask is replaced), or -ENOSPC, -ENOMEM */
int   fsn_add(int instance, const char *path, uint32_t mask, bool dir);
int   fsn_remove(int instance, int wd);                 /* 0 or -EINVAL */
/* Whole events into buf: the bytes, 0 when there is none, -EINVAL when the next does not fit in n */
long  fsn_read(int instance, void *buf, size_t n);
size_t fsn_pending(int instance);                       /* bytes waiting */
const void *fsn_key(int instance);                      /* what poll_notify() gets */

/* Something happened to the entry at `path`: its own watch and its folder's are told */
void  fsn_event(const char *path, uint32_t mask, uint32_t cookie, bool dir);
/* 'from' is now 'to', or is gone (to NULL): both folders are told, and watches move or end */
void  fsn_moved(const char *from, const char *to, bool dir);
