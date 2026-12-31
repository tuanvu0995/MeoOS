/* Error numbers that dav1d returns. Nothing reads `errno` itself: each file that sets it has its own. */
#pragma once
static int errno __attribute__((unused));
#define EPERM 1 /* dav1d.h looks at this one to decide the sign of its errors */
#define ENOENT 2
#define EINTR 4
#define EIO 5
#define EAGAIN 11
#define ENOMEM 12
#define EBUSY 16
#define EINVAL 22
#define ERANGE 34
#define ENOSYS 38
#define ENOPROTOOPT 92
