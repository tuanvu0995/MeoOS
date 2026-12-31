/* The way from the sound driver to the graphics driver's side of HDMI sound (include/igd_audio.h). Either of them can be
 * a module of its own, so they meet here, in the kernel. Built only with AUDIO=1. */
#include "igd_audio.h"
#include "c3os_syscall.h"
#ifdef CONFIG_MODULES
#include "kmod.h"
#endif

static const struct igd_audio_ops *volatile ops;

bool igd_audio_register(const struct igd_audio_ops *o)
{
    if (ops) return false;
#ifdef CONFIG_MODULES
    if (module_given_up(o)) return false;
#endif
    ops = o;
    return true;
}

void igd_audio_module_lost(const void *start, size_t size)
{
    uintptr_t at = (uintptr_t)ops, from = (uintptr_t)start;
    if (ops && at >= from && at - from < size) ops = NULL;
}

/* One read of `ops` for each call: a fault on another CPU can clear it in between */
int igd_audio_connected(void)
{
    const struct igd_audio_ops *o = ops;
    return o ? o->connected() : -C3_ENOSYS;
}
int igd_audio_info(struct igd_audio_info *out)
{
    const struct igd_audio_ops *o = ops;
    return o ? o->info(out) : -C3_ENOSYS;
}
int igd_audio_enable(uint32_t rate_hz)
{
    const struct igd_audio_ops *o = ops;
    return o ? o->enable(rate_hz) : -C3_ENOSYS;
}
void igd_audio_disable(void)
{
    const struct igd_audio_ops *o = ops;
    if (o) o->disable();
}
void igd_audio_halt(void)
{
    const struct igd_audio_ops *o = ops;
    if (o) o->halt();
}
