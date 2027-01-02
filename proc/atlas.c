/* atlas.c - the atlases and icon masks of the interface sizes 90, 125 and 150 % (docs/graphics/ui-scale.md). The image
 * holds them packed (gui/atlas_data.c). A block is unpacked into pool pages the first time it is needed and stays
 * until restart, so nobody can be left with a pointer to memory that is gone. Every program has the whole range
 * mapped as a shared object at USER_ATLAS_BASE: its first read of a block unpacks it. */
#include "proc.h"
#include "page.h"
#include "ksync.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "gfx_atlas.h"
#include "appicon.h"
#include "lzunpack.h"

static struct rmutex lock = RMUTEX_INIT;
/* One more block behind those of the sizes: the system's icon art (include/appicon.h, tools/genappicons.py).
 * It is not tied to a size; the kernel reads it through appicon_art(), programs through their system page. */
#define ART_BLOCK GFX_ATLAS_BLOCKS
#define BLOCKS (ART_BLOCK + 1)
extern const struct gfx_packed gfx_packed_art;
static const struct gfx_packed *packed_block(int which) { return which == ART_BLOCK ? &gfx_packed_art : gfx_atlas_block(which); }

static uint8_t *blocks[BLOCKS];                 /* NULL: not unpacked; set once, under the lock */

/* Where block 'which' lies in the range of the programs; which == BLOCKS: the range's length */
static uint64_t block_at(int which)
{
    uint64_t at = 0;
    for (int i = 0; i < which; i++) at += PAGE_ALIGN(packed_block(i)->raw);
    return at;
}

static void set_failed(int which, bool failed)
{
    struct c3_syspage *sp = syspage_addr();
    if (!sp) return;                            /* before the first program: there is nobody to tell */
    if (failed) __atomic_or_fetch(&sp->atlas_failed, 1u << which, __ATOMIC_RELEASE);
    else __atomic_and_fetch(&sp->atlas_failed, ~(1u << which), __ATOMIC_RELEASE);
}

/* The unpacked block, unpacking it if this is the first time; NULL: no memory for it now, or damaged */
static uint8_t *block(int which)
{
    rmutex_lock(&lock);
    uint8_t *b = blocks[which];
    if (!b) {
        const struct gfx_packed *p = packed_block(which);
        unsigned pages = (unsigned)(PAGE_ALIGN(p->raw) / PAGE_SIZE);
        uint32_t from = millis();
        b = page_alloc(pages);
        if (b && !(which == ART_BLOCK ? lz_unpack(p->data, p->packed, b, p->raw) : gfx_atlas_unpack(which, b))) { page_free_n(b, pages); b = NULL; }
        if (b) {
            if (which != ART_BLOCK) gfx_atlas_publish(which, b);
            __atomic_store_n(&blocks[which], b, __ATOMIC_RELEASE);
            kprintf("[atlas] block %d: %u KB from %u KB in %u ms\n", which, p->raw / 1024, p->packed / 1024, millis() - from);
        } else kprintf("[atlas] block %d: cannot be unpacked (%u KB)\n", which, p->raw / 1024);
        set_failed(which, !b);
    }
    rmutex_unlock(&lock);
    return b;
}

bool atlas_use(int percent)
{
    int k = percent == 90 ? 0 : percent == 125 ? 1 : percent == 150 ? 2 : -1;
    if (k < 0) return true;
    bool faces = block(k) != NULL, icons = block(GFX_SCALED_COUNT) != NULL;
    return faces && icons;
}

/* ---- the icon art ---- */

const struct appicon_art *appicon_art(void)
{
    uint8_t *b = __atomic_load_n(&blocks[ART_BLOCK], __ATOMIC_ACQUIRE);
    return (const struct appicon_art *)(b ? b : block(ART_BLOCK));
}

void *appicon_alloc(size_t n) { return kmalloc_owner(n, OWNER_KERNEL); }
void appicon_free(void *p) { kfree(p); }

/* Unpacked before the first program runs: without memory for it they are told there is none */
uint64_t atlas_art_user(void) { return appicon_art() ? USER_ATLAS_BASE + block_at(ART_BLOCK) : 0; }

/* ---- the range as programs have it ---- */

static void *range_page(void *obj, uint64_t off)
{
    (void)obj;
    for (int i = 0; i < BLOCKS; i++) {
        if (off >= block_at(i + 1)) continue;
        uint8_t *b = block(i);
        void *page = b ? b + (off - block_at(i)) : NULL;
        return page && page_ref(page) ? page : NULL;
    }
    return NULL;
}

static void range_hold(void *obj) { (void)obj; }        /* nothing to count: the blocks are never freed */

static const struct vma_ops range_ops = { .page = range_page, .ref = range_hold, .unref = range_hold };

bool atlas_map(struct proc *p)
{
    return vma_add_object(p, USER_ATLAS_BASE, USER_ATLAS_BASE + block_at(BLOCKS),
                          MM_R | MM_NOWRITE | MM_NOEXEC, &range_ops, NULL, 0);
}

void atlas_syspage(struct c3_syspage *sp)
{
    _Static_assert(sizeof(sp->scaled) / sizeof(sp->scaled[0]) == GFX_SCALED_COUNT, "a size the programs cannot see");
    for (int k = 0; k < GFX_SCALED_COUNT; k++)
        for (int i = 0; i < GFX_FONT_COUNT; i++) {
            const struct gfx_packed_face *f = &gfx_packed_fonts[k].face[i];
            uint64_t base = USER_ATLAS_BASE + block_at(k);
            sp->scaled[k][i] = (struct c3_font_info){ .glyphs = base + f->glyphs, .bits = base + f->bits,
                .count = f->count, .ascent = f->ascent, .descent = f->descent, .advance = f->advance };
        }
    sp->icons_scaled = USER_ATLAS_BASE + block_at(GFX_SCALED_COUNT);
}
