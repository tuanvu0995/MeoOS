/* See hda_guard.h. */
#include "hda_guard.h"
#include "c3os_syscall.h"     /* C3_ENODEV, C3_ENOSYS */

bool hda_watch_changed(struct hda_watch *w, int connected)
{
    if (!w->looked) {
        w->looked = true;
        w->connected = connected < 0 ? -1 : connected;
        return true;
    }
    if (connected < 0 || connected == w->connected) return false;
    w->connected = connected;
    return true;
}

bool hda_guard_allows(struct hda_guard *g, const struct hda_guard_ops *ops, bool *tripped)
{
    *tripped = false;
    if (!g->checked) {
        g->checked = true;
        if (ops->marker_exists()) {
            ops->disable();                 /* first: a marker is removed only once "off" is saved */
            ops->marker_remove();
            *tripped = true;
        }
    }
    return ops->enabled();
}

bool hda_guard_arm(struct hda_guard *g, const struct hda_guard_ops *ops)
{
    if (g->armed || g->proven) return true;
    if (ops->marker_write()) return false;
    g->armed = true;
    g->armed_ms = ops->now_ms();
    return true;
}

bool hda_guard_before_read(struct hda_guard *g, const struct hda_guard_ops *ops)
{
    return g->armed || !ops->marker_write();
}

void hda_guard_after_read(struct hda_guard *g, const struct hda_guard_ops *ops)
{
    if (!g->armed) ops->marker_remove();
}

void hda_guard_tick(struct hda_guard *g, const struct hda_guard_ops *ops)
{
    if (!g->armed || ops->now_ms() - g->armed_ms < HDA_GUARD_PROVEN_MS) return;
    ops->marker_remove();
    g->armed = false;
    g->proven = true;
}

void hda_guard_done(struct hda_guard *g, const struct hda_guard_ops *ops)
{
    if (!g->armed) return;
    ops->marker_remove();
    g->armed = false;
}

void hda_reader_stop(struct hda_reader *r, struct hda_guard *g, const struct hda_guard_ops *ops)
{
    if (r->again) hda_guard_after_read(g, ops);
    r->again = false;
}

void hda_reader_look(struct hda_reader *r, struct hda_guard *g, const struct hda_guard_ops *ops, int connected,
                     int (*read)(void))
{
    bool changed = hda_watch_changed(&r->watch, connected);
    if (changed) r->read = false;
    if (!changed && !r->again) return;
    if (r->watch.connected == 0 || (!changed && ops->now_ms() - r->since_ms >= HDA_READ_AGAIN_MS)) {
        hda_reader_stop(r, g, ops);
        return;
    }
    if (!hda_guard_before_read(g, ops)) {
        r->watch.looked = false;            /* no marker, no read: tried again */
        return;
    }
    int err = read();
    r->read = !err;
    /* without a graphics driver for it there is nobody to ask again */
    if (err && err != -C3_ENODEV && err != -C3_ENOSYS) {
        if (changed) r->since_ms = ops->now_ms();
        r->again = true;
        return;
    }
    r->again = false;
    hda_guard_after_read(g, ops);
}
