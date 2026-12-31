/* No files and no output here. libvpx only formats the text of its error messages with this, and MeoOS does not show them. */
#pragma once
#include <stdarg.h>
#include <stddef.h>
typedef struct FILE FILE;
#define stdout ((FILE *)0)
#define printf(...) ((void)0) /* in dav1d's debugging code, which is never on */
#define fprintf(...) ((void)0)

/* dav1d's debugging code writes pictures to files; nothing calls it */
static inline FILE *fopen(const char *path, const char *mode)
{
    return NULL;
}

static inline size_t fwrite(const void *data, size_t size, size_t count, FILE *file)
{
    return 0;
}

static inline int fclose(FILE *file)
{
    return 0;
}

static inline int vsnprintf(char *out, size_t size, const char *format, va_list args)
{
    if (size) out[0] = 0;
    return 0;
}
