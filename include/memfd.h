/* memfd.h - memory that is a file without a name (memfd_create, proc/memfd.c): what the file system calls of
 * proc/syscall.c ask it, and what mapping it needs. `obj` is the object of such a descriptor. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vfs.h"

struct pfd;
struct proc;

bool  memfd_is(const struct pfd *f);
long  memfd_truncate(const struct proc *p, void *obj, uint64_t size);   /* 0, -EPERM (sealed, restricted), -EINVAL */
long  memfd_allocate(const struct proc *p, void *obj, uint64_t end);    /* grow to end (at most INT64_MAX) if shorter;
                                                                         * 0, -EPERM; no page is taken */
long  memfd_seek(void *obj, int64_t off, int whence);           /* the new position, or -EINVAL */
void  memfd_stat(void *obj, struct vstat *st);
uint64_t memfd_blocks(void *obj);       /* st_blocks: 512-byte units of the pages its contents hold */
long  memfd_fcntl(const struct proc *p, void *obj, int cmd, uint64_t arg);      /* F_ADD_SEALS, F_GET_SEALS */

/* mmap() of a file that is not anonymous memory: MAP_SHARED of a memfd, `len` already rounded up to pages. The
 * address, -ENOSYS for any other file (those are read, not mapped), or a negative errno. */
long  memfd_mmap(struct proc *p, const uint64_t *args, uint64_t len);
/* mprotect(), with the memory lock held: a mapping of a memfd never becomes executable (-EACCES), and a player
 * cannot make one writable (-EPERM). 0 if it may. Write seals are in the mapping itself (MM_NOWRITE). */
long  memfd_protect_check(const struct proc *p, uint64_t start, uint64_t end, uint64_t prot);
/* Has p a mapping it could change something outside itself through: a writable one of a memfd, or one of a file
 * that writes back? Such a process cannot restrict itself to a player: the mapping would outlive the descriptor.
 * keep_memfd: memfds do not count (the codec readers, which hand their frames back through one). */
bool  memfd_maps_writable(struct proc *p, bool keep_memfd);
