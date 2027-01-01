/* The table of device files (devfile.h), with those that need no driver. Entries are only ever added: a
 * reader needs no lock, as the count moves only after an entry is complete. */
#include "kernel.h"
#include "devfile.h"
#include "smp.h"
#include "vfs.h"

#define RANDOM_CHUNK 256

static long null_read(void *obj, void *buf, size_t n)           { return 0; }
static long null_write(void *obj, const void *buf, size_t n)    { return (long)n; }
static long zero_read(void *obj, void *buf, size_t n)           { memset(buf, 0, n); return (long)n; }

static long full_write(void *obj, const void *buf, size_t n)    { return n ? VE_NOSPC : 0; }

/* Also urandom: one generator, and no estimate of entropy that could run out. All that was asked for is given,
 * as programs expect of them, in steps (the generator works with interrupts masked for one step at a time). */
static long random_read(void *obj, void *buf, size_t n)
{
    for (size_t done = 0; done < n; done += RANDOM_CHUNK) {
        size_t part = n - done < RANDOM_CHUNK ? n - done : RANDOM_CHUNK;
        if (random_get((uint8_t *)buf + done, part)) return VE_IO;     /* no hardware entropy yet */
    }
    return (long)n;
}

static const struct fdops null_ops = { .read = null_read, .write = null_write };
static const struct fdops zero_ops = { .read = zero_read, .write = null_write };
static const struct fdops random_ops = { .read = random_read, .write = null_write };

static const struct fdops full_ops = { .read = zero_read, .write = full_write };

static struct devfile files[DEVFILE_MAX] = {
    { "null", &null_ops, NULL, 0, DEV_NUMBER(1, 3) }, { "zero", &zero_ops, NULL, 0, DEV_NUMBER(1, 5) },
    { "full", &full_ops, NULL, 0, DEV_NUMBER(1, 7) }, { "random", &random_ops, NULL, 0, DEV_NUMBER(1, 8) },
    { "urandom", &random_ops, NULL, 0, DEV_NUMBER(1, 9) },
};
static volatile int count = 5;

const struct devfile *devfile_at(int index)
{
    return index >= 0 && index < count ? &files[index] : NULL;
}

const struct devfile *devfile_find(const char *name)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(files[i].name, name)) return &files[i];
    return NULL;
}

int devfile_register(const char *name, const struct fdops *ops, void *ctx, int perm, uint32_t number)
{
    if (!name || !name[0] || strchr(name, '/') || strlen(name) >= VNAME_MAX || !ops) return VE_INVAL;
    int r = 0;
    irq_state_t f = arch_irq_save();
    if (devfile_find(name)) r = VE_EXIST;
    else if (count == DEVFILE_MAX) r = VE_NOSPC;
    else {
        files[count] = (struct devfile){ name, ops, ctx, perm, number };
        smp_mb();                               /* the entry is complete before a reader can reach it */
        count++;
    }
    arch_irq_restore(f);
    return r;
}
