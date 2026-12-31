/* fdops.h - what an open object can do, behind a file descriptor of a process (proc.h) or a device file
 * (devfile.h). Every operation is optional unless its caller says otherwise. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct proc;

/* FD_CLOEXEC of a descriptor, kept in the flags of its slot (struct pfd, proc.h) with Linux's O_CLOEXEC value.
 * It belongs to the number, not to the object: a duplicate, a received or an inherited descriptor starts without
 * it. Nothing runs a program in place yet, so it has no effect besides being reported. */
#define PFD_CLOEXEC 02000000u

/* Also in the flags of a slot, outside Linux's O_* values: a file the user picked for the app (proc/sys_filepick.c).
 * Changing its mode, owner or times is refused without a question to the user. A duplicate keeps it. */
#define PFD_GIVEN   0x40000000u

struct fdops {
    long (*read)(void *obj, void *buf, size_t n);
    long (*write)(void *obj, const void *buf, size_t n);
    long (*ioctl)(void *obj, unsigned long req, uint64_t arg, struct proc *p);
    void (*close)(void *obj);
    long (*nonblock)(void *obj, bool on);   /* fcntl(F_SETFL) changed O_NONBLOCK; 0 or -errno */
    bool (*ref)(void *obj);     /* one more process holds the object and will close() it once more. An object
                                   without it (and not the terminal) cannot be passed to a new process */
    bool (*more)(void *obj);    /* for streams: a further read() would return at once (read() then goes on filling
                                   the caller's buffer) */
    /* What the object is ready for now: POLLIN, POLLOUT, POLLHUP, POLLERR (poll.h). Never sleeps and takes no
     * driver lock. Whoever changes the answer calls poll_notify() with the object, or with a key that this
     * function named with poll_watch(). NULL: always ready to read and write, as a file is. */
    unsigned (*poll)(void *obj);
    /* Device files only (devfile.h): make the object of one open() call. p is the process that opens, NULL for
     * the kernel; flags are VO_* (vfs.h). 0 and *obj, or a negative errno. NULL: obj is the registered ctx. */
    int  (*open)(void *ctx, const struct proc *p, int flags, void **obj);
    /* A process that restricts itself may keep this descriptor (it opens no way out: a pipe end, a playback
     * stream). Without it the descriptor must be closed first, unless it is a file opened only for reading, for
     * which this may still say no (a device file). */
    bool (*keep)(void *obj);
    /* read() returns whole records and splits none. It is given a buffer of the kernel, not the caller's pages one
     * at a time, so that a page boundary cannot divide the room for a record. No record is above 512 bytes. */
    bool records;
    /* Device files, and descriptors a driver installs: mmap() of the descriptor. a[0..5] are the call's arguments,
     * len its length rounded to pages. The address, or a negative errno. NULL: it cannot be mapped. */
    long (*mmap)(void *obj, struct proc *p, const uint64_t *a, uint64_t len);
    /* pread64() and pwrite64() of an object that is not a file of the disk: at `off`, no position is moved.
     * off + n does not exceed INT64_MAX. NULL: the call is refused (-EBADF). */
    long (*pread)(void *obj, void *buf, size_t n, uint64_t off);
    long (*pwrite)(void *obj, const void *buf, size_t n, uint64_t off);
    /* lseek() of an object that is not a file of the disk. NULL: -ESPIPE. */
    long (*lseek)(void *obj, int64_t off, int whence);
};
