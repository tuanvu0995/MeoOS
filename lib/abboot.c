/* The loader's choice of a system slot (abboot.h) */
#include "abboot.h"

static bool save(const struct ab_io *io, const struct ab_boot_ops *ops, struct ab_state *st, struct ab_boot *out)
{
    if (!ab_state_save(io, st)) return true;
    out->unsaved = true;
    ops->event(ops->ctx, AB_BOOT_SAVE_FAILED, 0, st);
    return false;
}

/* A pending slot failed: record it and make the slot unbootable for good (its header is erased), so that even a
 * rebuilt boot state can never pick it again. The state is saved first. */
static void give_up(const struct ab_io *io, const struct ab_boot_ops *ops, struct ab_state *st, int slot,
                    uint8_t result, struct ab_boot *out)
{
    st->slot_status[slot] = AB_SLOT_BAD;
    st->slot_version[slot] = 0;
    st->pending = AB_NONE;
    st->tries = 0;
    st->last_result = result;
    st->failed_slot = (uint8_t)slot;
    save(io, ops, st, out);
    ops->erase(ops->ctx, slot);
}

/* Both state copies unreadable: rebuild from what the slots hold. Nothing on the disk says which of two systems was
 * ever confirmed, so of two that differ the older one is taken for good and the newer one gets a trial again. */
static int rebuild(const struct ab_io *io, const struct ab_boot_ops *ops, struct ab_state *st, struct ab_boot *out)
{
    struct ab_image *h = &out->image;
    uint32_t ver[2] = { 0, 0 };
    bool ok[2];
    ops->event(ops->ctx, AB_BOOT_REBUILD, 0, st);
    for (int s = 0; s < 2; s++) {
        ok[s] = ops->check(ops->ctx, s, h);
        if (ok[s]) ver[s] = h->version;
    }
    if (!ok[0] && !ok[1]) return AB_BOOT_NO_STATE;
    ab_state_init(st);
    st->active = st->last_good = (uint8_t)(ok[1] && (!ok[0] || ver[1] < ver[0]) ? AB_SLOT_B : AB_SLOT_A);
    for (int s = 0; s < 2; s++) {
        st->slot_status[s] = ok[s] ? AB_SLOT_GOOD : AB_SLOT_EMPTY;
        st->slot_version[s] = ver[s];
    }
    if (ok[0] && ok[1] && ver[0] != ver[1]) {
        st->pending = (uint8_t)(1 - st->active);
        st->slot_status[st->pending] = AB_SLOT_PENDING;
        st->tries = AB_TRIES;
    }
    st->last_result = AB_RES_STATE_REBUILT;
    save(io, ops, st, out);
    return AB_BOOT_OK;
}

int ab_boot_select(const struct ab_io *io, const struct ab_boot_ops *ops, struct ab_boot *out)
{
    struct ab_state st;
    out->result = AB_RES_OK;
    out->failed = AB_NONE;
    out->trial = false;
    out->unsaved = false;
    if (ab_state_load(io, &st, NULL)) {
        int err = rebuild(io, ops, &st, out);
        if (err) return err;
        out->result = AB_RES_STATE_REBUILT;
    }
    int slot = st.active;
    ops->event(ops->ctx, AB_BOOT_STATE, slot, &st);

    if (st.pending <= 1) {
        if (st.tries > 0) {
            st.tries--;
            st.boot_count++;
            if (save(io, ops, &st, out)) {               /* before the attempt: a crash costs a try */
                slot = st.pending;
                out->trial = true;
                ops->event(ops->ctx, AB_BOOT_TRY, slot, &st);
            }                                       /* uncounted tries have no end: the active slot instead */
        } else {
            ops->event(ops->ctx, AB_BOOT_NEVER_CONFIRMED, st.pending, &st);
            out->failed = st.pending;
            out->result = AB_RES_ROLLBACK_NO_CONFIRM;
            give_up(io, ops, &st, out->failed, out->result, out);
        }
    }

    enum ab_load got = ops->load(ops->ctx, slot, &out->image);
    if (got != AB_LOAD_OK && out->trial) {
        ops->event(ops->ctx, AB_BOOT_TRIAL_REJECTED, slot, &st);
        out->failed = (uint8_t)slot;
        out->result = AB_RES_ROLLBACK_VERIFY;
        if (got == AB_LOAD_REJECTED) give_up(io, ops, &st, out->failed, out->result, out);
        slot = st.active;
        out->trial = false;
        got = ops->load(ops->ctx, slot, &out->image);
    }
    if (got != AB_LOAD_OK) {                        /* the active slot is damaged: the other one may still be good */
        int other = 1 - slot;
        if (other == out->failed || st.slot_status[other] != AB_SLOT_GOOD ||
            ops->load(ops->ctx, other, &out->image) != AB_LOAD_OK)
            return AB_BOOT_NO_SLOT;
        out->failed = (uint8_t)slot;
        out->result = AB_RES_FALLBACK_ACTIVE_BAD;
        ops->event(ops->ctx, AB_BOOT_FALLBACK, other, &st);
        if (got == AB_LOAD_REJECTED) {              /* a slot that only could not be read keeps its place */
            st.slot_status[slot] = AB_SLOT_BAD;
            st.active = st.last_good = (uint8_t)other;
            st.pending = AB_NONE;
            st.tries = 0;
            st.last_result = out->result;
            st.failed_slot = out->failed;
            save(io, ops, &st, out);
        }
        slot = other;
    }
    out->slot = (uint8_t)slot;
    return AB_BOOT_OK;
}
