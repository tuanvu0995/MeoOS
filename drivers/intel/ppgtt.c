/* ppgtt.h. The entry encodings are those of i915 v6.12 (gt/gen8_ppgtt.c, gen12_pte_encode and gen8_pde_encode),
 * restated; see NOTICE.md.
 *
 * On hardware: "State" in docs/graphics/intel-render-design.md. */
#include <string.h>
#include "ppgtt.h"
#include "c3os_syscall.h"

struct ppgtt_table {
    uint64_t *entry;                            /* the page the GPU reads */
    struct ppgtt_table *child[PPGTT_ENTRIES];   /* levels 1 to 3 */
    struct ppgtt_table *next;                   /* detached, waiting to be freed */
    uint32_t used;                              /* entries that are not empty */
};

uint64_t ppgtt_pte(uint64_t phys, enum ppgtt_cache cache)
{
    uint64_t pte = phys | PPGTT_PRESENT | PPGTT_RW;
    if (cache & 1) pte |= PPGTT_PAT0;
    if (cache & 2) pte |= PPGTT_PAT1;
    return pte;                                 /* PAT2 stays 0: indexes 4 to 7 are write-back again */
}

/* A table, cached write-back */
uint64_t ppgtt_pde(uint64_t phys) { return phys | PPGTT_PRESENT | PPGTT_RW; }

static unsigned index_of(uint64_t va, int level) { return (unsigned)(va >> (12 + 9 * level)) & (PPGTT_ENTRIES - 1); }

static void set(struct ppgtt *vm, struct ppgtt_table *t, unsigned i, uint64_t value)
{
    t->entry[i] = value;
    vm->mem->flush(vm->mem->ctx, &t->entry[i], sizeof(value));
}

/* How many of the n pages from va on have their entries in one page table */
static uint32_t run_of(uint64_t va, uint32_t n)
{
    uint32_t room = PPGTT_ENTRIES - index_of(va, 0);
    return n < room ? n : room;
}

static void fill(struct ppgtt *vm, uint64_t *entry, uint64_t value)
{
    for (unsigned i = 0; i < PPGTT_ENTRIES; i++) entry[i] = value;
    vm->mem->flush(vm->mem->ctx, entry, RENDER_PAGE);
}

static struct ppgtt_table *table_new(struct ppgtt *vm, int level)
{
    struct ppgtt_table *t = vm->mem->alloc(vm->mem->ctx, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->entry = vm->mem->page(vm->mem->ctx);
    if (!t->entry) {
        vm->mem->free(vm->mem->ctx, t);
        return NULL;
    }
    fill(vm, t->entry, vm->empty[level]);
    return t;
}

static void table_free(struct ppgtt *vm, struct ppgtt_table *t)
{
    vm->mem->page_free(vm->mem->ctx, t->entry);
    vm->mem->free(vm->mem->ctx, t);
}

int ppgtt_init(struct ppgtt *vm, const struct igd_mem *mem)
{
    memset(vm, 0, sizeof(*vm));
    vm->mem = mem;
    /* scratch page, then a table of each lower level that leads to it */
    for (int l = 0; l < PPGTT_LEVELS; l++) {
        vm->scratch[l] = mem->page(mem->ctx);
        if (!vm->scratch[l]) goto fail;
        if (l) fill(vm, vm->scratch[l], vm->empty[l - 1]);
        uint64_t phys = mem->phys(mem->ctx, vm->scratch[l]);
        vm->empty[l] = l ? ppgtt_pde(phys) : ppgtt_pte(phys, PPGTT_UC);
    }
    vm->root = table_new(vm, PPGTT_LEVELS - 1);
    if (vm->root) return 0;
fail:
    ppgtt_destroy(vm);
    return -C3_ENOMEM;
}

static void destroy_tree(struct ppgtt *vm, struct ppgtt_table *t, int level)
{
    for (unsigned i = 0; level && i < PPGTT_ENTRIES; i++)
        if (t->child[i]) destroy_tree(vm, t->child[i], level - 1);
    table_free(vm, t);
}

void ppgtt_destroy(struct ppgtt *vm)
{
    if (vm->root) vm->mem->invalidate(vm->mem->ctx, ppgtt_root_phys(vm));     /* before any table is reused */
    if (vm->root) destroy_tree(vm, vm->root, PPGTT_LEVELS - 1);
    for (int l = 0; l < PPGTT_LEVELS; l++)
        if (vm->scratch[l]) vm->mem->page_free(vm->mem->ctx, vm->scratch[l]);
    vm->root = NULL;
    memset(vm->scratch, 0, sizeof(vm->scratch));
}

uint64_t ppgtt_root_phys(const struct ppgtt *vm) { return vm->mem->phys(vm->mem->ctx, vm->root->entry); }

/* The page table that covers va, or NULL: there is none (create false) or no memory for it */
static struct ppgtt_table *leaf(struct ppgtt *vm, uint64_t va, bool create)
{
    struct ppgtt_table *t = vm->root;
    for (int l = PPGTT_LEVELS - 1; l > 0; l--) {
        unsigned i = index_of(va, l);
        if (!t->child[i]) {
            if (!create) return NULL;
            struct ppgtt_table *c = table_new(vm, l - 1);
            if (!c) return NULL;
            t->child[i] = c;
            t->used++;
            set(vm, t, i, ppgtt_pde(vm->mem->phys(vm->mem->ctx, c->entry)));
        }
        t = t->child[i];
    }
    return t;
}

/* Detach the empty tables on the way to va, lowest first */
static void prune(struct ppgtt *vm, uint64_t va, struct ppgtt_table **dead)
{
    struct ppgtt_table *path[PPGTT_LEVELS] = { [PPGTT_LEVELS - 1] = vm->root };
    int low = PPGTT_LEVELS - 1;
    while (low > 0 && path[low]->child[index_of(va, low)]) {
        path[low - 1] = path[low]->child[index_of(va, low)];
        low--;
    }
    for (int l = low; l < PPGTT_LEVELS - 1 && !path[l]->used; l++) {
        struct ppgtt_table *parent = path[l + 1];
        unsigned i = index_of(va, l + 1);
        set(vm, parent, i, vm->empty[l + 1]);
        parent->child[i] = NULL;
        parent->used--;
        path[l]->next = *dead;
        *dead = path[l];
    }
}

/* Free the tables the empty ones of [va, va + n pages) leave behind; the GPU forgets them first */
static void release(struct ppgtt *vm, uint64_t va, uint32_t n)
{
    struct ppgtt_table *dead = NULL;
    uint64_t end = va + (uint64_t)n * RENDER_PAGE, span = (uint64_t)PPGTT_ENTRIES * RENDER_PAGE;
    for (uint64_t at = va & ~(span - 1); at < end; at += span) prune(vm, at, &dead);
    vm->mem->invalidate(vm->mem->ctx, ppgtt_root_phys(vm));
    while (dead) {
        struct ppgtt_table *next = dead->next;
        table_free(vm, dead);
        dead = next;
    }
}

static bool range_ok(uint64_t va, uint32_t n)
{
    return n && !(va & (RENDER_PAGE - 1)) && va < PPGTT_LIMIT && (uint64_t)n <= (PPGTT_LIMIT - va) / RENDER_PAGE;
}

int ppgtt_bind(struct ppgtt *vm, uint64_t va, void *const *pages, uint32_t n, enum ppgtt_cache cache)
{
    if (!range_ok(va, n)) return -C3_EINVAL;
    /* every table and every free entry first, so that a failure has nothing to undo but empty tables */
    for (uint32_t i = 0; i < n; i++) {
        uint64_t at = va + (uint64_t)i * RENDER_PAGE;
        struct ppgtt_table *t = leaf(vm, at, true);
        int r = !t ? -C3_ENOMEM : t->entry[index_of(at, 0)] != vm->empty[0] ? -C3_EBUSY : 0;
        if (r) {
            release(vm, va, i + 1);
            return r;
        }
    }
    /* one flush for the entries of a table: eight of them share a cache line */
    for (uint32_t i = 0, run; i < n; i += run) {
        uint64_t at = va + (uint64_t)i * RENDER_PAGE;
        struct ppgtt_table *t = leaf(vm, at, false);
        uint64_t *entry = &t->entry[index_of(at, 0)];
        run = run_of(at, n - i);
        for (uint32_t k = 0; k < run; k++) entry[k] = ppgtt_pte(vm->mem->phys(vm->mem->ctx, pages[i + k]), cache);
        vm->mem->flush(vm->mem->ctx, entry, run * sizeof(*entry));
        t->used += run;
    }
    return 0;
}

int ppgtt_unbind(struct ppgtt *vm, uint64_t va, uint32_t n)
{
    if (!range_ok(va, n)) return -C3_EINVAL;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t at = va + (uint64_t)i * RENDER_PAGE;
        struct ppgtt_table *t = leaf(vm, at, false);
        if (!t || t->entry[index_of(at, 0)] == vm->empty[0]) return -C3_EINVAL;
    }
    for (uint32_t i = 0, run; i < n; i += run) {
        uint64_t at = va + (uint64_t)i * RENDER_PAGE;
        struct ppgtt_table *t = leaf(vm, at, false);
        uint64_t *entry = &t->entry[index_of(at, 0)];
        run = run_of(at, n - i);
        for (uint32_t k = 0; k < run; k++) entry[k] = vm->empty[0];
        vm->mem->flush(vm->mem->ctx, entry, run * sizeof(*entry));
        t->used -= run;
    }
    release(vm, va, n);
    return 0;
}
