#pragma once
/* each thread's own (user/lib/thread.c); only programs use errno */
int *__errno_location(void);
#define errno (*__errno_location())
