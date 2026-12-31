/* winanim.c - running window transitions and their pictures (gui/winanim.h, docs/animations.md).
 * Compiled for the host by tools/anim-test.sh. */
#include "kernel.h"
#include "winanim.h"

/* Pixels in whole pages (proc/sys_c3.c) */
void *win_px_alloc(size_t bytes);
void  win_px_free(void *px, size_t bytes);

static struct anim_set set;                         /* all zero: nothing runs */
static struct { int id; struct winanim_pic pic; } pics[ANIM_MAX];

static bool composited;                             /* winanim_set_gpu() */
static int room_w, room_h;

void winanim_set_gpu(bool composites, int w, int h)
{
    composited = composites;
    room_w = w;
    room_h = h;
}

static bool gpu_composite(void)
{
#ifdef WIN_ANIM_TEST
    return true;                    /* test build: the transitions run also where nothing draws their poses */
#else
    return composited;
#endif
}

bool winanim_on(void) { return anim_enabled(gpu_composite()); }

uint32_t *winanim_pic_alloc(int w, int h) { return win_px_alloc((size_t)w * h * 4); }

static void pic_free(struct winanim_pic *p)
{
    if (p->px) win_px_free(p->px, (size_t)p->w * p->h * 4);
    p->px = NULL;
}

static void pic_drop(int id)
{
    for (int i = 0; i < ANIM_MAX; i++)
        if (pics[i].pic.px && pics[i].id == id) pic_free(&pics[i].pic);
}

static struct display_rect rect_of(struct anim_pose p)
{
    return (struct display_rect){ p.x, p.y, p.x + p.w, p.y + p.h };
}

/* A free place for the picture of 'id' among those of the other transitions: at the origin, right of one or
 * below one. Places never move while their transition runs. */
static bool place(int id, struct winanim_pic *pic)
{
    pic->x = pic->y = 0;
    if (!room_w && !room_h) return true;
    for (int c = 0; c < 1 + 2 * ANIM_MAX; c++) {
        int x = 0, y = 0;
        if (c) {
            const struct winanim_pic *o = &pics[(c - 1) / 2].pic;
            if (!o->px) continue;
            x = (c & 1) ? o->x + o->w : o->x;
            y = (c & 1) ? o->y : o->y + o->h;
        }
        bool ok = x + pic->w <= room_w && y + pic->h <= room_h;
        for (int i = 0; i < ANIM_MAX && ok; i++) {
            const struct winanim_pic *o = &pics[i].pic;
            if (!o->px || pics[i].id == id) continue;
            ok = x >= o->x + o->w || o->x >= x + pic->w || y >= o->y + o->h || o->y >= y + pic->h;
        }
        if (ok) { pic->x = x; pic->y = y; return true; }
    }
    return false;
}

bool winanim_start(int id, enum anim_kind kind, struct anim_pose frame, const struct anim_pose *other,
                   struct winanim_pic pic, uint64_t now_us)
{
    struct anim_pose from, to;
    anim_poses(kind, frame, other, &from, &to);
    if ((pic.px && !place(id, &pic)) || !anim_start(&set, id, kind, from, to, now_us)) {
        pic_free(&pic);
        return false;
    }
    pic_drop(id);
    /* A free place exists: there are as many as transitions, and only running ones own a picture */
    for (int i = 0; i < ANIM_MAX && pic.px; i++)
        if (!pics[i].pic.px) {
            pics[i].id = id;
            pics[i].pic = pic;
            pic.px = NULL;
        }
    pic_free(&pic);
#ifdef WIN_ANIM_TEST
    kprintf("[anim] start id=%d kind=%d\n", id, (int)kind);
#endif
    return true;
}

int winanim_frame(uint64_t now_us, struct display_rect *out)
{
    struct anim_step steps[ANIM_MAX];
    int n = 0, count = anim_step(&set, now_us, steps);
    for (int i = 0; i < count; i++) {
        out[n++] = rect_of(steps[i].prev);
        out[n++] = rect_of(steps[i].pose);
        if (!steps[i].done) continue;
        pic_drop(steps[i].id);
#ifdef WIN_ANIM_TEST
        kprintf("[anim] done id=%d kind=%d\n", steps[i].id, (int)steps[i].kind);
#endif
    }
    return n;
}

bool winanim_gate(bool composites, bool secure, int w, int h)
{
    winanim_set_gpu(composites && !secure, w, h);
    if (!winanim_active() || (!secure && winanim_on())) return false;
    winanim_cancel_all();
    return true;
}

int winanim_list(struct winanim_now *out)
{
    int n = 0;
    for (int i = 0; i < ANIM_MAX; i++) {
        if (!set.a[i].used) continue;
        out[n] = (struct winanim_now){ .id = set.a[i].id, .pose = set.a[i].last };
        for (int k = 0; k < ANIM_MAX; k++)
            if (pics[k].pic.px && pics[k].id == set.a[i].id) out[n].pic = pics[k].pic;
        n++;
    }
    return n;
}

bool winanim_active(void) { return anim_active(&set); }

bool winanim_running(int id) { return anim_running(&set, id); }

bool winanim_cancel(int id, struct display_rect *last)
{
    struct anim_pose pose;
    if (!anim_cancel(&set, id, &pose)) return false;
    pic_drop(id);
    *last = rect_of(pose);
#ifdef WIN_ANIM_TEST
    kprintf("[anim] cancel id=%d\n", id);
#endif
    return true;
}

void winanim_cancel_all(void)
{
#ifdef WIN_ANIM_TEST
    if (anim_active(&set)) kprintf("[anim] cancel all\n");
#endif
    anim_cancel_all(&set);
    for (int i = 0; i < ANIM_MAX; i++) pic_free(&pics[i].pic);
}
