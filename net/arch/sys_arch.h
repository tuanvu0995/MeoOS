/* lwIP OS layer on top of the MeoOS kernel */
#pragma once
#include "kernel.h"

struct sys_mbox;
typedef sem_t *sys_sem_t;
typedef sem_t *sys_mutex_t;
typedef struct sys_mbox *sys_mbox_t;
typedef int sys_thread_t;

#define sys_sem_valid(s)            (*(s) != NULL)
#define sys_sem_set_invalid(s)      (*(s) = NULL)
#define sys_mutex_valid(m)           (*(m) != NULL)
#define sys_mutex_set_invalid(m)     (*(m) = NULL)
#define sys_mbox_valid(m)           (*(m) != NULL)
#define sys_mbox_set_invalid(m)     (*(m) = NULL)
