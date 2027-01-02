/* Program loader: turns the calling kernel task into a user process running an ELF file.
 *
 * Programs come from two places:
 *   - the system image: ELF files linked into the read-only kernel image (/system/apps/<name>). Their code
 *     and constants are mapped straight from the image, shared by all instances, and cost no RAM.
 *     Only these are "system apps" (struct proc.is_system).
 *   - the disk: /data/apps/<id>/app.elf (installed apps) or any ELF file named by its path. Loaded into
 *     private pages.
 * Accepted: ELF64, little endian: ET_EXEC linked at USER_BASE (user/app.ld), or ET_DYN (static-PIE and dynamic
 * programs), placed at a random address. A program on the disk may name a dynamic linker (PT_INTERP): that file
 * is loaded beside it and started first.
 *
 * A file that the page cache can map is not read in: each segment becomes a private view of the file, whose pages
 * appear when they are touched. The system image, and a file of a disk driver that cannot map, are copied. */
#include "proc.h"
#include "compose_gate.h"
#include "pkg.h"
#include "sandbox.h"
#include "c3os.h"
#include "c3os_syscall.h"
#include "users.h"
#include "helper.h"
#include "pagecache.h"
#include "signal.h"
#include "pathbuf.h"
#include "perm.h"
#include "devmark.h"
#include "disks.h"
#include "pgrp.h"

void proc_fds_init(struct proc *p);

struct elf_hdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_phdr { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; };
enum { ET_EXEC = 2, ET_DYN = 3, PT_LOAD = 1, PT_INTERP = 3, PT_NOTE = 4, PF_X = 1, PF_W = 2 };
/* A position-independent program is placed at a random step in the first part of the program area, which ends
 * where mmap() begins (the heap grows from the end of the program towards it) */
#define AUXV_PAIRS  19                  /* of build_stack(), AT_NULL included */
#define PIE_STEP    0x10000ull          /* bytes between two places, more if a segment asks for more alignment */
#define PIE_SLOTS   1024u               /* 64 MB of places */
#define ELF_MACHINE ARCH_ELF_MACHINE

struct image {
    const uint8_t *mem;         /* in the system image, or NULL */
    uint64_t size;
    int fd;                     /* a file otherwise */
    struct pgfile *file;        /* the same file in the page cache, NULL: its segments are copied */
};

static int img_read(struct image *im, uint64_t off, void *dst, uint64_t n)
{
    if (off > im->size || n > im->size - off) return -C3_ENOEXEC;
    if (im->mem) { memcpy(dst, im->mem + off, n); return 0; }
    if (im->fd < 0) {                           /* a system program that is read from the running slot */
        uint8_t *d = dst;
        while (n) {
            uint32_t in = (uint32_t)(off & (PAGE_SIZE - 1));
            uint64_t len = n < PAGE_SIZE - in ? n : PAGE_SIZE - in;
            uint8_t *page = pagecache_page(im->file, off - in);
            if (!page) return -C3_EIO;
            memcpy(d, page + in, len);
            page_free(page);
            d += len; off += len; n -= len;
        }
        return 0;
    }
    if (vfs_seek(im->fd, (int64_t)off, 0) < 0) return -C3_EIO;
    uint8_t *d = dst;
    while (n) {
        int r = vfs_read(im->fd, d, n > 0x8000 ? 0x8000 : (uint32_t)n);
        if (r <= 0) return -C3_EIO;
        d += r; n -= (uint64_t)r;
    }
    return 0;
}

/* An app id: 1 to 31 characters of a-z, 0-9 and '-'. Nothing else, and no dots: the id is a folder name
 * (/data/apps/<id>, <home>/.appdata/<id>), fits proc->app_id[32], and is a column of /proc/procs that must not
 * contain a space. The sandbox, the package installer and the SDK use the same rule. */
static bool valid_id(const char *s)
{
    int n = 0;
    for (; s[n]; n++)
        if (!((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= '0' && s[n] <= '9') || s[n] == '-')) return false;
    return n >= 1 && n <= 31;
}

/* Names a system app also answers to. The program sees the name it was called by in argv[0]. */
static const struct { const char *name, *app; } aliases[] = {
    { "tar", "archive-tool" },  { "gzip", "archive-tool" }, { "gunzip", "archive-tool" },
    { "zcat", "archive-tool" }, { "zip", "archive-tool" },  { "unzip", "archive-tool" },
    { "base64", "shtools" },    { "cmp", "shtools" },       { "diff", "shtools" },
    { "expr", "shtools" },      { "md5sum", "shtools" },    { "mktemp", "shtools" },
    { "patch", "shtools" },     { "pgrep", "shtools" },     { "pkill", "shtools" },
    { "readlink", "shtools" },  { "realpath", "shtools" },  { "sha256sum", "shtools" },
    { "curl", "wget" }, { "comm", "shtools" }, { "killall", "shtools" },
    { "nl", "shtools" }, { "nproc", "shtools" }, { "od", "shtools" },
    { "paste", "shtools" }, { "rev", "shtools" }, { "split", "shtools" },
    { "tac", "shtools" }, { "less", "shtools" }, { "more", "shtools" },
    { "grep", "shtools" }, { "find", "shtools" }, { "sed", "shtools" },
    { "devtools", "software" }, { "pkg", "software" },
};

static const char *alias_target(const char *name)
{
    for (unsigned i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++)
        if (!strcmp(aliases[i].name, name)) return aliases[i].app;
    return name;
}

const char *proc_cmd_name(int n)
{
    const struct sysapp *app = sysimg_at(n);
    if (app) return app->name;
    int apps = 0;
    while (sysimg_at(apps)) apps++;
    unsigned i = (unsigned)(n - apps);
    return i < sizeof(aliases) / sizeof(aliases[0]) ? aliases[i].name : NULL;
}

/* The installer belongs to the install stick (docs/installer-design.md). One image serves the stick and the
 * installed disk, so this asks where the system was started from: disk_root_data() is true only when its data is
 * on an internal disk. */
bool proc_app_absent(const char *name)
{
    uint64_t addr, len;
    return !strcmp(name, "installer") && disk_root_data(&addr, &len);
}

/* Is `name` a program? Gives the path it would be loaded from.
 *   name without '/':  a system app (or an alias of one), then an installed app
 *   a path:            that file (or /system/apps/<name or alias>) */
bool proc_resolve(const char *name, char *path, int max)
{
    struct vstat st;
    if (!strchr(name, '/')) {
        name = alias_target(name);
        if (proc_app_absent(name)) return false;
        if (sysimg_find(name)) { ksnprintf(path, max, "/system/apps/%s", name); return true; }
        if (!valid_id(name) && !task_developer()) return false;
        ksnprintf(path, max, "/data/apps/%s/app.elf", name);
        if (vfs_stat(path, &st) == 0 && st.type == VT_FILE) return true;
        /* for who carries the developer mark, the tools too (docs/developer-tools.md) */
        if (!task_developer()) return false;
        ksnprintf(path, max, "/usr/bin/%s", name);
        return vfs_stat(path, &st) == 0 && st.type == VT_FILE;
    }
    PATH_BUF(abs);
    if (!abs || vfs_resolve(name, abs)) return false;
    if (!strncmp(abs, "/system/apps/", 13)) {
        const char *app = alias_target(abs + 13);      /* what `which grep` prints can be run */
        if (!sysimg_find(app) || proc_app_absent(app)) return false;
        ksnprintf(path, max, "/system/apps/%s", app);
        return true;
    } else {
        if (vfs_stat(abs, &st) || st.type != VT_FILE) return false;
        uint8_t magic[4];                               /* only ELF files and scripts ("#!") are programs */
        int fd = vfs_open(abs, VO_READ);
        if (fd < 0) return false;
        int r = vfs_read(fd, magic, 4);
        vfs_close(fd);
        if (!(r >= 2 && !memcmp(magic, "#!", 2)) && (r != 4 || memcmp(magic, "\177ELF", 4))) return false;
    }
    strlcpy(path, abs, (size_t)max);
    return true;
}

/* The identity of a process follows from where its program was loaded, nothing else */
static void set_identity(struct proc *p, const char *path, bool system, bool app_task)
{
    p->is_system = system;
    strlcpy(p->exe, path, sizeof(p->exe));
    if (p->of_caller) {                                     /* a helper of a library: app_id is the caller's */
        p->helper = true;
        return;
    }
    if (system) { strlcpy(p->app_id, path + 13, sizeof(p->app_id)); return; }
    char owner[HELPER_NAME_MAX];
    if (helper_path_id(path, owner) && !sysimg_find(owner)) {   /* a helper is its app (load_allowed() let it in) */
        strlcpy(p->app_id, owner, sizeof(p->app_id));
        p->helper = true;
        return;
    }
    if (!strncmp(path, "/data/apps/", 11)) {
        char id[32];
        const char *s = path + 11, *e = strchr(s, '/');
        /* app.elf, or the program of a task when the service manager starts it. Anybody else who runs another
         * program of a package gets none of the app's rights. */
        if (e && (size_t)(e - s) < sizeof(id) && (app_task || !strcmp(e, "/app.elf"))) {
            memcpy(id, s, (size_t)(e - s));
            id[e - s] = 0;
            if (valid_id(id) && !sysimg_find(id)) { strlcpy(p->app_id, id, sizeof(p->app_id)); return; }
        }
    }
    uint32_t h = 2166136261u;                           /* any other file: an id derived from its path */
    for (const char *c = path; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    ksnprintf(p->app_id, sizeof(p->app_id), "file-%08x", (unsigned)h);
}

/* A program under an app's libexec/ runs as that app, and only when the app itself asked for it (st->helper,
 * docs/helpers.md): not by path from the shell, a service or a system app */
static bool load_allowed(const char *path, const struct proc_start *st)
{
    /* the folder of data packages holds nothing that is ever a program, whatever it contains */
    if (!strncmp(path, PKG_LANG_DIR "/", sizeof(PKG_LANG_DIR))) return false;
    char owner[HELPER_NAME_MAX];
    return helper_path_id(path, owner) == (st && st->helper);
}

/* The rights of a segment, or -errno if it cannot be loaded at all. Where it goes was checked by its caller. */
static int segment_prot(const struct image *im, const struct elf_phdr *ph)
{
    if (ph->memsz < ph->filesz || ph->vaddr + ph->memsz < ph->vaddr ||
        !user_range(ph->vaddr, ph->vaddr + ph->memsz) || ((ph->vaddr ^ ph->offset) & (PAGE_SIZE - 1))) return -C3_ENOEXEC;
    if (ph->offset > im->size || ph->filesz > im->size - ph->offset) return -C3_ENOEXEC;
    int prot = MM_R | ((ph->flags & PF_W) ? MM_W : 0) | ((ph->flags & PF_X) ? MM_X : 0);
    return (prot & MM_W) && (prot & MM_X) ? -C3_ENOEXEC : prot;
}

/* A segment as ranges: the file's pages, then anonymous memory for what the file does not hold (bss). Where bss
 * begins inside the last page of the file, the rest of that page is cleared, in a copy. */
static int map_segment(struct proc *p, struct image *im, const struct elf_phdr *ph)
{
    int prot = segment_prot(im, ph);
    if (prot < 0) return prot;
    if ((prot & MM_W) && (p->code & CODE_PACKAGE)) prot |= MM_NOEXEC;   /* as for any view it may write */
    uint64_t start = ph->vaddr & ~(uint64_t)(PAGE_SIZE - 1), end = PAGE_ALIGN(ph->vaddr + ph->memsz);
    uint64_t file_end = ph->vaddr + ph->filesz, mapped = ph->filesz ? PAGE_ALIGN(file_end) : start;
    if (mapped > start) {
        pagecache_ref(im->file);
        if (!vma_add_file(p, start, mapped, prot, im->file, ph->offset - (ph->vaddr - start))) {
            pagecache_unref(im->file);
            return -C3_ENOMEM;
        }
    }
    if (end > mapped && !vma_add(p, mapped, end, VMA_ANON, prot & ~MM_NOEXEC)) return -C3_ENOMEM;
    if (ph->memsz > ph->filesz && mapped > file_end) {
        if (!(prot & MM_W)) return -C3_ENOEXEC;
        if (clear_user(p, file_end, mapped - file_end)) return -C3_ENOMEM;
    }
    return 0;
}

static int load_segment(struct proc *p, struct image *im, const struct elf_phdr *ph)
{
    int prot = segment_prot(im, ph);
    if (prot < 0) return prot;
    uint64_t start = ph->vaddr & ~(uint64_t)(PAGE_SIZE - 1), end = PAGE_ALIGN(ph->vaddr + ph->memsz);
    uint64_t file_end = ph->vaddr + ph->filesz;
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        uint64_t off = ph->offset - (ph->vaddr - start) + (va - start);    /* file offset of this page */
        /* Read-only pages of a system app whose bytes are all in the image: map the image itself */
        bool whole = va + PAGE_SIZE <= PAGE_ALIGN(file_end) && off + PAGE_SIZE <= im->size;
        if (im->mem && !(prot & MM_W) && whole && !((uintptr_t)(im->mem + off) & (PAGE_SIZE - 1)) && ph->memsz == ph->filesz) {
            if (mm_lookup(&p->mem->mm, va, NULL)) continue;          /* shared with the previous segment */
            if (mm_map(&p->mem->mm, va, (void *)(uintptr_t)(im->mem + off), prot | MM_KEEP)) return -C3_ENOMEM;
            continue;
        }
        int have = 0;
        uint8_t *page = mm_lookup(&p->mem->mm, va, &have);
        if (page && (have & MM_KEEP)) return -C3_ENOEXEC;       /* segments share a page in a way we do not support */
        if (!page) {
            task_nokill_enter();                                /* as in proc_fault(): nobody's until mapped */
            page = page_alloc(1);
            if (page && mm_map(&p->mem->mm, va, page, prot)) { page_free(page); page = NULL; }
            task_nokill_leave();
            if (!page) return -C3_ENOMEM;
        } else if ((prot & MM_W) && !(have & MM_W)) {
            if (have & MM_X) return -C3_ENOEXEC;                /* a page is never writable and executable */
            mm_protect(&p->mem->mm, va, have | prot);
        } else if ((prot & MM_X) && (have & MM_W)) return -C3_ENOEXEC;
        uint64_t from = va > ph->vaddr ? va : ph->vaddr;
        uint64_t to = va + PAGE_SIZE < file_end ? va + PAGE_SIZE : file_end;
        if (to > from) {
            int r = img_read(im, ph->offset + (from - ph->vaddr), page + (from - va), to - from);
            if (r) return r;
            if (prot & MM_X) mm_sync_code(page);                /* the page was mapped before its code was there */
        }
    }
    return 0;
}

static void find_manifest(struct proc *p, struct image *im, const struct elf_phdr *ph)
{
    uint8_t note[1024 + 32];
    uint64_t n = ph->filesz < sizeof(note) ? ph->filesz : sizeof(note);
    if (img_read(im, ph->offset, note, n)) return;
    for (uint64_t o = 0; o + 12 <= n; ) {
        uint32_t namesz, descsz, type;
        memcpy(&namesz, note + o, 4); memcpy(&descsz, note + o + 4, 4); memcpy(&type, note + o + 8, 4);
        uint64_t name = o + 12, desc = name + ((namesz + 3) & ~3u);
        if (desc > n || descsz > n - desc) return;
        if (type == 1 && namesz == 5 && !memcmp(note + name, "c3os", 5) && descsz && descsz <= 1024) {
            if (im->mem) p->manifest = im->mem + ph->offset + desc, p->manifest_owned = false;
            else {
                uint8_t *m = kmalloc_owner(descsz, OWNER_KERNEL);
                if (!m) return;
                memcpy(m, note + desc, descsz);
                p->manifest = m;
                p->manifest_owned = true;
            }
            p->manifest_len = (uint16_t)descsz;
            return;
        }
        o = desc + ((descsz + 3) & ~3u);
    }
}

/* The 16 bytes of AT_RANDOM (a C library seeds its stack protector with them). Starting a program never waits
 * for entropy: while the generator is not seeded (a machine without a hardware source), they come from a weak
 * source and one line on the console says so. Keys and nonces use getrandom(), which never falls back. */
static void at_random(uint8_t rnd[16])
{
    static bool warned;
    static uint64_t weak;
    if (random_get(rnd, 16) == 0) return;
    if (!warned) kprintf("[proc] WARNING: no hardware entropy, AT_RANDOM of new processes is predictable\n");
    warned = true;
    for (int i = 0; i < 16; i++) {
        weak = (weak ^ platform_time_us()) * 6364136223846793005ull + 1442695040888963407ull;
        rnd[i] = (uint8_t)(weak >> 56);
    }
}

/* A folder of the calling user, closed to everybody else. Made when it is missing, so that an app finds its
 * data folder in place; one lookup when it is there. A user without a home folder simply gets none. */
static void make_private_dir(const char *dir)
{
    struct vstat st;
    if (vfs_stat(dir, &st)) vfs_mkdir_mode(dir, 0700);
}

/* The data folder of an app, <home>/.appdata/<id>, and its parent. Looking costs several reads of the disk, so
 * a folder that was seen is not looked for again until something has been removed or renamed since. */
#define SEEN_DIRS 16
static struct { uint32_t generation; uint16_t uid; char path[96]; } seen[SEEN_DIRS];
static unsigned seen_next;

static void make_app_dirs(char *path, size_t parent_len)
{
    uint32_t generation = vfs_tree_generation();
    uint16_t uid = current_task->uid;
    irq_state_t f = arch_irq_save();
    bool found = false;
    for (int i = 0; i < SEEN_DIRS && !found; i++)
        found = seen[i].generation == generation && seen[i].uid == uid && !strcmp(seen[i].path, path);
    arch_irq_restore(f);
    if (found) return;
    path[parent_len] = 0;
    make_private_dir(path);
    path[parent_len] = '/';
    make_private_dir(path);
    struct vstat st;
    if (strlen(path) >= sizeof(seen[0].path) || vfs_stat(path, &st)) return;   /* no home folder: nothing to keep */
    f = arch_irq_save();
    unsigned slot = seen_next++ % SEEN_DIRS;
    seen[slot].generation = generation;
    seen[slot].uid = uid;
    strlcpy(seen[slot].path, path, sizeof(seen[slot].path));
    arch_irq_restore(f);
}

/* What the headers of an ELF file say before anything of it is loaded */
#define PHDR_MAX 64             /* program headers; large programs of other toolchains have more than 16 */

struct image_plan {
    struct elf_hdr eh;
    uint64_t base;              /* added to every address of the file: 0 for a fixed program */
    uint64_t start, end;        /* of the lowest and the highest segment, without the base */
    uint64_t align;             /* the largest of the segments: the base of a position-independent file has it */
    uint64_t phdr;              /* without the base: the program headers in memory, or 0 */
    bool     shared_page;       /* two segments meet in one page: they can only be copied */
    char     interp[VPATH_MAX]; /* the dynamic linker it names, or empty */
};

static int refuse(const char *path, const char *why)
{
    kprintf("[proc] %s: cannot run: %s\n", path, why);
    return -C3_ENOEXEC;
}

/* Read and check the headers as a whole. Segments must be in address order and must not overlap, as the ELF
 * format has it. */
static int scan_image(struct image *im, struct image_plan *plan)
{
    struct elf_hdr *eh = &plan->eh;
    int r = img_read(im, 0, eh, sizeof(*eh));
    if (r) return r;
    if (memcmp(eh->ident, "\177ELF\2\1", 6) || (eh->type != ET_EXEC && eh->type != ET_DYN) ||
        eh->machine != ELF_MACHINE || eh->phentsize != sizeof(struct elf_phdr) || eh->phnum > PHDR_MAX) return -C3_ENOEXEC;
    uint64_t end = 0, ph_bytes = (uint64_t)eh->phnum * sizeof(struct elf_phdr);
    plan->align = PAGE_SIZE;
    for (int i = 0; i < eh->phnum; i++) {
        struct elf_phdr ph;
        r = img_read(im, eh->phoff + (uint64_t)i * sizeof(ph), &ph, sizeof(ph));
        if (r) return r;
        if (ph.type == PT_INTERP) {
            if (ph.filesz < 2 || ph.filesz > sizeof(plan->interp)) return -C3_ENOEXEC;
            r = img_read(im, ph.offset, plan->interp, ph.filesz);
            if (r) return r;
            if (plan->interp[ph.filesz - 1] || plan->interp[0] != '/') return -C3_ENOEXEC;
        }
        if (ph.type != PT_LOAD || !ph.memsz) continue;
        if (ph.vaddr >= USER_TOP || ph.memsz >= USER_TOP || ph.vaddr < end) return -C3_ENOEXEC;
        bool power = !(ph.align & (ph.align - 1));
        /* beyond a step, an alignment has to be one that a base inside the program area can have */
        if (eh->type == ET_DYN && ph.align > PIE_STEP && (!power || ph.align > USER_BRK_END - USER_BASE))
            return -C3_ENOEXEC;
        if (power && ph.align > plan->align) plan->align = ph.align;
        if (!end) plan->start = ph.vaddr;
        if (end && (ph.vaddr & ~(uint64_t)(PAGE_SIZE - 1)) < PAGE_ALIGN(end)) plan->shared_page = true;
        end = ph.vaddr + ph.memsz;
        if (eh->phoff >= ph.offset && ph.filesz >= ph_bytes && eh->phoff - ph.offset <= ph.filesz - ph_bytes)
            plan->phdr = ph.vaddr + (eh->phoff - ph.offset);
    }
    plan->end = end;
    return 0;
}

/* Where the program goes: all of it stays below USER_BRK_END, except a program linked at a fixed address below
 * USER_BASE, which has to lie in the low window (include/mm.h) */
static int place_program(struct image_plan *plan, const char *path)
{
    if (plan->eh.type == ET_DYN) {
        uint64_t room = USER_BRK_END - USER_BASE;
        uint64_t step = plan->align > PIE_STEP ? plan->align : PIE_STEP;
        uint64_t first = (USER_BASE + step - 1) & ~(step - 1), skip = first - USER_BASE;
        if (plan->end >= room || skip >= room - plan->end) return -C3_ENOEXEC;
        uint64_t slots = (room - plan->end - skip) / step + 1;
        uint32_t r = 0;
        if (random_get(&r, sizeof(r))) r = 0;               /* not seeded: the first place */
        plan->base = first + (uint64_t)(r % (slots < PIE_SLOTS ? slots : PIE_SLOTS)) * step;
    } else if (plan->start < USER_BASE) {
        if (plan->start < USER_LOW_BASE || plan->end > USER_LOW_END)
            return refuse(path, "it is linked below the place programs are loaded; link it as static-PIE");
    } else if (plan->end > USER_BRK_END) {
        return -C3_ENOEXEC;
    }
    return 0;
}

/* The PT_LOAD segments at plan->base, mapped from the page cache where that is possible, copied where not */
static int load_segments(struct proc *p, struct image *im, const struct image_plan *plan)
{
    bool map = im->file && !plan->shared_page;
    for (int i = 0; i < plan->eh.phnum; i++) {
        struct elf_phdr ph;
        int r = img_read(im, plan->eh.phoff + (uint64_t)i * sizeof(ph), &ph, sizeof(ph));
        if (r) return r;
        if (ph.type == PT_NOTE && !p->manifest && !p->of_caller) find_manifest(p, im, &ph);
        if (ph.type != PT_LOAD || !ph.memsz) continue;
        ph.vaddr += plan->base;
        r = map ? map_segment(p, im, &ph) : load_segment(p, im, &ph);
        if (r) return r;
    }
    return 0;
}

/* Open a file of the disk as an image; it is read, or mapped, as the process's user */
static int img_open(struct image *im, const char *path, struct pgfile **held)
{
    struct vstat st;
    *im = (struct image){ NULL, 0, -1, NULL };
    if (vfs_stat(path, &st)) return -C3_ENOENT;
    im->size = st.size;
    im->fd = vfs_open(path, VO_READ);
    if (im->fd < 0) return im->fd;
    task_nokill_enter();
    if (pagecache_open(im->fd, false, &im->file)) im->file = NULL;
    *held = im->file;
    task_nokill_leave();
    return 0;
}

static void img_close(struct image *im, struct pgfile **held)
{
    task_nokill_enter();
    if (im->file) pagecache_unref(im->file);
    *held = NULL;
    task_nokill_leave();
    if (im->fd >= 0) vfs_close(im->fd);
    im->file = NULL;
    im->fd = -1;
}

/* ---- a system program with a dynamic linker from outside the system ----
 * A program of the system image has a standing that no file of the disk may borrow, so it names no dynamic
 * linker. The one exception (docs/security.md): it was started with every right of the mask taken away and
 * perm_loader_allowed() says yes. It then runs without that standing (load_program()), and the linker and every
 * folder above it must be root's alone, with no link on the way. */
#ifdef C3_TESTS
bool proc_test_loader_allowed(const struct proc *p, const char *abs);     /* proc/proc_test.c */
#endif

static bool loader_allowed(const struct proc *p, const char *abs)
{
#ifdef C3_TESTS
    if (proc_test_loader_allowed(p, abs)) return true;
#endif
    return perm_loader_allowed(p, abs);
}

static bool roots_alone(const struct vstat *st, int type) { return st->type == type && code_trusted_file(st); }

/* Every folder above abs (which has no link in it). Only root can change one that passes, so what was seen here
 * cannot be swapped by anybody else before the file below it is opened. */
bool proc_folders_trusted(const char *abs)
{
    PATH_BUF(dir);
    if (!dir) return false;
    for (const char *end = abs; end; end = strchr(end + 1, '/')) {
        size_t n = end == abs ? 1 : (size_t)(end - abs);
        memcpy(dir, abs, n);
        dir[n] = 0;
        struct vstat st;
        if (vfs_stat(dir, &st) || !roots_alone(&st, VT_DIR)) return false;
    }
    return true;
}

bool proc_file_is_roots(const char *path)
{
    PATH_BUF(abs);
    struct vfs_resolved res;
    struct vstat st;
    return abs && !vfs_realpath("/", path, VFS_FOLLOW_LAST | VFS_NO_LINKS, NULL, abs, &res) && proc_folders_trusted(abs) &&
           !vfs_stat(abs, &st) && roots_alone(&st, VT_FILE);
}

/* Open the outside linker `path` into im: 0, -C3_ENOENT when it is not there, -C3_EACCES when it may not be used.
 * The owner and mode that count are those of the file that was opened. */
static int open_outside_loader(struct proc *p, const char *path, struct image *im, struct pgfile **held)
{
    PATH_BUF(abs);
    if (!abs) return -C3_ENOMEM;
    struct vfs_resolved res;
    int r = vfs_realpath("/", path, VFS_FOLLOW_LAST | VFS_NO_LINKS, NULL, abs, &res);
    if (r == VE_NOENT) return -C3_ENOENT;
    if (r || !loader_allowed(p, abs) || !proc_folders_trusted(abs)) return -C3_EACCES;
    r = img_open(im, abs, held);
    if (r) return r;
    struct vstat st;
    if (vfs_fstat(im->fd, &st) || !roots_alone(&st, VT_FILE)) {
        img_close(im, held);
        return -C3_EACCES;
    }
    return 0;
}

/* The dynamic linker a program names, in the mmap area. It runs as the program does, with its identity. It is only
 * mapped, never copied: it changes the rights of its own pages, which takes ranges. */
static int load_interp(struct proc *p, const char *path, uint64_t *base, uint64_t *entry)
{
    struct image im;
    struct image_plan *plan = kmalloc(sizeof(*plan));
    if (!plan) return -C3_ENOMEM;
    memset(plan, 0, sizeof(*plan));
    /* the dynamic linker is code the program names: a package's may only name root's */
    struct vstat st;
    PATH_BUF(abs);
    if (!abs) { kfree(plan); return -C3_ENOMEM; }
    int r;
    if (p->outside_loader) {
        r = open_outside_loader(p, path, &im, &p->mem->loading[1]);
        if (r) {
            kprintf("[proc] %s: cannot run: its dynamic linker is not there or may not be used\n", p->exe);
            kfree(plan);
            return r;
        }
        goto opened;
    }
    if (proc_realpath(p, "/", path, VFS_FOLLOW_LAST, abs) && !abs[0])
        strlcpy(abs, path, VPATH_MAX);                            /* too long: img_open() says so */
    if ((p->code & CODE_PACKAGE) && (!vfs_code_path(abs) || !strncmp(abs, SBX_CODEC_ROOT "/", sizeof(SBX_CODEC_ROOT)) ||
                                     vfs_stat(abs, &st) || !code_trusted_file(&st))) {
        kfree(plan);
        return refuse(path, "the dynamic linker of an installed app must be installed code of root's that nobody else may write");
    }
    if (p->developer && !strncmp(abs, "/system/", 8)) {
        kfree(plan);
        return refuse(path, "a developer tool cannot use a dynamic linker of the system image");
    }
    r = img_open(&im, abs, &p->mem->loading[1]);
    if (r) {
        r = refuse(path, "a program names it as its dynamic linker, and it is not there or may not be read");
    } else {
opened:
        /* the linker runs with the program's mark: one that could not have it itself takes it away */
        if (p->developer) p->developer = devmark_linker(im.fd, abs, p->uid);
        r = scan_image(&im, plan);
        if (!r && (plan->eh.type != ET_DYN || plan->shared_page || !im.file)) r = -C3_ENOEXEC;
        if (!r) {                       /* room for the file wherever the next multiple of its alignment is */
            uint64_t at = proc_mmap_find(p, PAGE_ALIGN(plan->end) + plan->align - PAGE_SIZE);
            plan->base = (at + plan->align - 1) & ~(plan->align - 1);
            if (!at) r = -C3_ENOMEM;
        }
        if (!r) r = load_segments(p, &im, plan);
        if (!r && plan->eh.entry >= plan->end) r = -C3_ENOEXEC;
        *base = plan->base;
        *entry = plan->base + plan->eh.entry;
        img_close(&im, &p->mem->loading[1]);
    }
    kfree(plan);
    return r;
}

/* One word of the start-up vector, and one string with the word that points at it */
static int put_word(struct proc *p, uint64_t *slot, uint64_t v)
{
    if (copy_to_user(p, *slot, &v, sizeof(v))) return -1;
    *slot += sizeof(v);
    return 0;
}

static int put_string(struct proc *p, uint64_t *slot, uint64_t *at, const char *s)
{
    size_t n = strlen(s) + 1;
    if (copy_to_user(p, *at, s, n) || put_word(p, slot, *at)) return -1;
    *at += n;
    return 0;
}

/* Arguments, environment and the auxiliary vector on the new stack, laid out as on Linux:
 * sp -> argc, argv[0..argc-1], NULL, envp[...], NULL, auxv pairs, AT_NULL; the strings above. The caller has
 * checked the limits (PROC_ARGS_MAX, PROC_ARGS_BYTES), so the whole block is a bounded number of pages. */
static uint64_t build_stack(struct proc *p, int argc, char **argv, const struct image_plan *plan,
                            uint64_t interp_base, const char *const *extra, char *const *given)
{
    char env_data[64 + 48], env_cache[sizeof(env_data) + 16], env_home[8 + 48];
    const char *envp[6 + DEVENV_VARS + PROC_START_ENV + PROC_ENV_MAX];
    struct devenv dev;
    struct user u;
    int envc = 0;
    bool own_path = false;
    for (char *const *e = given; e && *e; e++) own_path |= !strncmp(*e, "PATH=", 5);
    bool developer = proc_is_developer(p);
    if (!own_path && !developer) envp[envc++] = "PATH=/system/apps";
    envp[envc++] = p->uid ? "USER=user" : "USER=root";
    /* the app's private data folder belongs to the user: <home>/.appdata/<id> (a home of "/" adds no slash) */
    const char *home = user_by_uid(p->uid, &u) || !strcmp(u.home, "/") ? "" : u.home;
    ksnprintf(env_home, sizeof(env_home), "HOME=%s", *home ? home : "/");
    envp[envc++] = env_home;
    if (developer) {
        /* no data folder of its own: a marked program writes in ~/Developer only */
        int n = devenv_vars(home, given, &dev);
        for (int i = 0; i < n; i++) envp[envc++] = dev.var[i];
        ksnprintf(env_data, sizeof(env_data), "%s/Developer/tmp", home);
        make_app_dirs(env_data, strlen(env_data) - strlen("/tmp"));
    } else if (!p->composer && !p->restrict_level && !(p->deny & PROC_NO_FILES)) {
        /* no data folder for one that may not open a file, nor for the composer: nothing is kept of it */
        int data = ksnprintf(env_data, sizeof(env_data), "C3_APPDATA=%s/.appdata", home);
        ksnprintf(env_data + data, sizeof(env_data) - (size_t)data, "/%s", p->app_id);
        make_app_dirs(env_data + 11, (size_t)data - 11);
        envp[envc++] = env_data;
        /* where a program of Linux keeps what it can make again; it makes the last level itself */
        ksnprintf(env_cache, sizeof(env_cache), "XDG_CACHE_HOME=%s/cache", env_data + 11);
        envp[envc++] = env_cache;
    }
    for (int i = 0; extra && i < PROC_START_ENV && extra[i]; i++)
        if (strlen(extra[i]) < 256) envp[envc++] = extra[i];
    for (int i = 0; given && i < PROC_ENV_MAX && given[i]; i++) {
        const char *e = given[i];           /* the identity variables are the system's to set */
        if (strncmp(e, "USER=", 5) && strncmp(e, "HOME=", 5) && strncmp(e, "C3_APPDATA=", 11) &&
            (developer || strncmp(e, "XDG_CACHE_HOME=", 15))) envp[envc++] = e;     /* another app's, from the parent */
    }

    /* The strings go to the top of the stack, the vector of words below them. Both are written straight into
     * the pages of the process, one piece at a time: nothing here grows with the number of arguments. */
    size_t exe_len = strlen(p->exe) + 1;
    size_t text = 16 + exe_len + sizeof(ARCH_UNAME);        /* the AT_RANDOM bytes, AT_EXECFN, AT_PLATFORM */
    for (int i = 0; i < argc; i++) text += strlen(argv[i]) + 1;
    for (int i = 0; i < envc; i++) text += strlen(envp[i]) + 1;
    uint64_t words = 1 + ((uint64_t)argc + 1) + ((uint64_t)envc + 1) + 2 * AUXV_PAIRS;
    uint64_t at = USER_STACK_TOP - text;                    /* where the next string goes */
    uint64_t sp = (at - words * 8) & ~15ull, slot = sp;     /* where the next word goes */

    if (put_word(p, &slot, (uint64_t)argc)) return 0;
    p->mem->args = at;
    for (int i = 0; i < argc; i++) if (put_string(p, &slot, &at, argv[i])) return 0;
    p->mem->args_bytes = at - p->mem->args;
    if (put_word(p, &slot, 0)) return 0;
    for (int i = 0; i < envc; i++) if (put_string(p, &slot, &at, envp[i])) return 0;
    if (put_word(p, &slot, 0)) return 0;
    uint8_t rnd[16];
    at_random(rnd);
    if (copy_to_user(p, at, rnd, 16)) return 0;
    if (copy_to_user(p, at + 16, p->exe, exe_len)) return 0;
    if (copy_to_user(p, at + 16 + exe_len, ARCH_UNAME, sizeof(ARCH_UNAME))) return 0;
    const uint64_t auxv[2 * AUXV_PAIRS] = {             /* Linux's numbers; no vDSO, so no AT_SYSINFO_EHDR */
        3, plan->phdr ? plan->base + plan->phdr : 0,    /* AT_PHDR */
        4, sizeof(struct elf_phdr),                     /* AT_PHENT */
        5, plan->phdr ? plan->eh.phnum : 0,             /* AT_PHNUM */
        6, PAGE_SIZE,                                   /* AT_PAGESZ */
        7, interp_base,                                 /* AT_BASE: of the dynamic linker, or 0 */
        9, plan->base + plan->eh.entry,                 /* AT_ENTRY: of the program */
        11, p->uid,                                     /* AT_UID */
        12, p->uid,                                     /* AT_EUID */
        13, p->gid,                                     /* AT_GID */
        14, p->gid,                                     /* AT_EGID */
        15, at + 16 + exe_len,                          /* AT_PLATFORM: what uname() calls the machine */
        16, arch_user_hwcap(),                          /* AT_HWCAP */
        17, 100,                                        /* AT_CLKTCK */
        23, 0,                                          /* AT_SECURE: no program changes who it runs as */
        25, at,                                         /* AT_RANDOM */
        26, 0,                                          /* AT_HWCAP2: nothing of it is offered */
        31, at + 16,                                    /* AT_EXECFN */
        51, arch_signal_stack_min(),                    /* AT_MINSIGSTKSZ */
        0, 0,                                           /* AT_NULL */
    };
    if (copy_to_user(p, slot, auxv, sizeof(auxv))) return 0;
    return sp;
}

extern const uint8_t __fonts_start[], __fonts_end[];

/* The parts of a start request that change the calling task itself: its user and working directory */
static int start_task(const struct proc_start *st)
{
    struct task *t = current_task;
    if (st->uid >= 0 && st->gid < 0) return -C3_EINVAL;    /* a user without a group would keep the caller's */
    bool other = (st->uid >= 0 && st->uid != t->uid) || (st->gid >= 0 && st->gid != t->gid);
    if (other && t->uid != 0) return -C3_EPERM;
    if (!compose_uid_ok(st->uid, st->composer)) return -C3_EPERM;      /* nothing else runs under that account */
    if (st->gid >= 0) t->gid = (uint16_t)st->gid;
    if (st->uid >= 0) t->uid = (uint16_t)st->uid;
    return st->cwd ? vfs_chdir(st->cwd) : 0;
}

/* Files in place of the terminal for fds 0, 1 and 2 (the log of a service). They are opened here, in the task
 * of the new process and as its user, so they belong to it and are closed with it. */
static int start_stdio(struct proc *p, const struct proc_start *st)
{
    for (int i = 0; i < 3; i++) {
        if (!st->stdio[i]) continue;
        if (i == 2 && st->stdio[1] && !strcmp(st->stdio[1], st->stdio[2])) { p->fds[2] = p->fds[1]; continue; }
        int kfd = vfs_open(st->stdio[i], i ? VO_WRITE | VO_CREAT | VO_APPEND : VO_READ);
        if (kfd < 0) return kfd;
        proc_fd_set_file(p, i, kfd, i ? 1 | 02000 : 0);     /* O_WRONLY | O_APPEND, or O_RDONLY */
    }
    return 0;
}

/* ---- scripts ----
 * A file that starts with "#!" is run by the interpreter it names, with that line's argument and the script's path
 * put in front of the caller's arguments (without the caller's argv[0]). One level: the interpreter is a program. */
struct script {
    char interp[SHEBANG_MAX], arg[SHEBANG_MAX];
    char path[VPATH_MAX];                   /* the interpreter, resolved: what is loaded */
    char *argv[PROC_ARGS_MAX + 1];
};

/* /bin is not a folder of files here but the names of the shell's commands, which cannot be loaded. A script that
 * names /bin/sh or /bin/bash means the program of that name, which the developer tools put into /usr/bin, so it gets
 * that one, as on a system where the two folders are one. Without such a file the line stays as written. */
static void bin_interpreter(char interp[SHEBANG_MAX])
{
    char usr[SHEBANG_MAX + 4];
    struct vstat st;
    if (strncmp(interp, "/bin/", 5)) return;
    ksnprintf(usr, sizeof(usr), "/usr%s", interp);
    if (strlen(usr) < SHEBANG_MAX && vfs_stat(usr, &st) == 0 && st.type == VT_FILE) strlcpy(interp, usr, SHEBANG_MAX);
}

/* im is the opened file at `path`. 0 and *out == NULL: not a script, im is as it was. 0 and *out: im is now the
 * interpreter and *out (the caller frees it) says how it is started. Else -errno. */
static int open_script(struct proc *p, const char *path, int argc, char **argv, struct image *im,
                       struct script **out)
{
    char head[SHEBANG_MAX];
    size_t n = im->size < sizeof(head) ? (size_t)im->size : sizeof(head);
    *out = NULL;
    if (n < 2) return 0;
    if (img_read(im, 0, head, (uint32_t)n)) return -C3_EIO;
    if (head[0] != '#' || head[1] != '!') return 0;
    /* a package's program is its ELF file: a script would run it as the interpreter, without the app's identity */
    if (!strncmp(path, "/data/", 6)) return -C3_ENOEXEC;
    struct script *s = kmalloc(sizeof(*s));
    if (!s) return -C3_ENOMEM;
    int r = -C3_ENOEXEC;
    if (shebang_parse(head, n, s->interp, s->arg)) goto fail;
    r = proc_may_execute(path);             /* a text file is not a program until somebody says so */
    if (r) goto fail;
    p->developer = devmark_decide(p, im->fd);          /* the script has to be in a developer place too */
    bin_interpreter(s->interp);
    r = (int)proc_realpath(p, "/", s->interp, VFS_FOLLOW_LAST, s->path);
    if (r) goto fail;
    r = -C3_EACCES;                         /* no program of the system or of a package is an interpreter */
    if (devmark_under_system(s->path) || !strncmp(s->path, "/data/", 6)) goto fail;
    r = proc_may_execute(s->path);
    if (r) goto fail;
    int k = 0;
    s->argv[k++] = s->interp;
    if (s->arg[0]) s->argv[k++] = s->arg;
    s->argv[k++] = (char *)path;
    r = -C3_E2BIG;
    for (int i = 1; i < argc; i++) {
        if (k == PROC_ARGS_MAX) goto fail;
        s->argv[k++] = argv[i];
    }
    s->argv[k] = NULL;
    size_t bytes = 0;
    for (int i = 0; i < k; i++) bytes += strlen(s->argv[i]) + 1;
    if (bytes > PROC_ARGS_BYTES) goto fail;
    img_close(im, &p->mem->loading[0]);
    r = img_open(im, s->path, &p->mem->loading[0]);
    if (r) goto fail;
    *out = s;
    return 0;
fail:
    kfree(s);
    return r;
}

/* The program at `path` into the empty address space of p, which becomes it: identity, segments and dynamic
 * linker, stack, system page and fonts. extra: further variables of a kernel caller (proc_start.env); envp: the
 * environment given by whoever starts it. */
static int load_program(struct proc *p, const char *path, int argc, char **argv, const char *const *extra,
                        char *const *envp, uint64_t *pc, uint64_t *sp)
{
    size_t arg_bytes = 0, env_bytes = 0;
    int envc = 0;
    if (argc < 0 || argc > PROC_ARGS_MAX) return -C3_E2BIG;
    for (int i = 0; i < argc; i++) arg_bytes += strlen(argv[i]) + 1;
    for (; envp && envp[envc] && envc <= PROC_ENV_MAX; envc++) env_bytes += strlen(envp[envc]) + 1;
    /* never cut silently: the program would misbehave */
    if (arg_bytes > PROC_ARGS_BYTES || envc > PROC_ENV_MAX || env_bytes > PROC_ENV_BYTES) return -C3_E2BIG;

    struct image im = { NULL, 0, -1, NULL };
    struct script *script = NULL;
    const struct sysapp *sa = !strncmp(path, "/system/apps/", 13) ? sysimg_find(path + 13) : NULL;
    bool updated = false;
    uint32_t copy = 0;
    if (sa) {
        task_nokill_enter();
        updated = sysupdate_open(sa->name, &im.file, &im.size, &copy);
        if (updated) p->mem->loading[0] = im.file;
        task_nokill_leave();
    }
    if (sa && !updated) {
        im.size = (uint64_t)(sa->end - sa->start);
        if (!sysimg_released()) im.mem = sa->start;
        else {
            task_nokill_enter();
            int e = sysimg_open(sa, &im.file);
            p->mem->loading[0] = e ? NULL : im.file;
            task_nokill_leave();
            if (e) return e;
        }
    }
    else if (!sa) {
        int e = img_open(&im, path, &p->mem->loading[0]);
        if (e) return e;
        if ((e = open_script(p, path, argc, argv, &im, &script))) {
            img_close(&im, &p->mem->loading[0]);
            return e;
        }
        if (script) {
            path = script->path;
            argv = script->argv;
            for (argc = 0; argv[argc]; argc++) { }
        }
    }
    p->developer = devmark_decide(p, im.fd);            /* before the stack is built and the sandbox is told */
    p->update_version = copy;
    p->started_ms = millis();
    set_identity(p, path, sa != NULL, p->app_task);
    p->code = !sa && !strncmp(path, "/data/apps/", 11) ? CODE_PACKAGE : 0;
    p->outside_loader = false;
    p->app_task = false;                        /* it was said of this program, not of one it may start */

    int r = -C3_ENOMEM;
    struct image_plan *plan = kmalloc(sizeof(*plan));   /* freed below, or with the task */
    if (!plan) goto out;
    memset(plan, 0, sizeof(*plan));
    r = scan_image(&im, plan);
    if (!r && plan->interp[0] && sa) {
        if (strncmp(plan->interp, "/system/", 8) && (p->deny & C3_SPAWN_MASK) == C3_SPAWN_MASK) {
            /* No standing from here on, before anything is mapped: not a system program, nothing granted, and
             * held to the rules for code like an installed app */
            p->is_system = false;
            p->outside_loader = true;
            p->code = CODE_PACKAGE;
        } else r = refuse(path, "a system app cannot name a dynamic linker");
    }
    if (!r) r = place_program(plan, path);
    if (!r) r = load_segments(p, &im, plan);
    if ((r == -C3_ENOEXEC || r == -C3_EIO) && p->update_version) sysupdate_unloadable(sa->name, p->update_version);
    p->of_caller = false;
    if (r) goto out;
    uint64_t top = plan->base + PAGE_ALIGN(plan->end), entry = plan->base + plan->eh.entry, interp_base = 0;
    if (entry < plan->base + plan->start || entry >= top) r = -C3_ENOEXEC;
    if (!r && plan->interp[0]) r = load_interp(p, plan->interp, &interp_base, &entry);
    if (r) goto out;

    /* heap (grows with brk), stack, and the two shared read-only areas */
    p->mem->image_start = plan->base + plan->start;
    p->mem->brk_start = p->mem->brk = p->mem->image_end = top;
    r = -C3_ENOMEM;
    if (!vma_add(p, USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP, VMA_ANON, MM_R | MM_W)) goto out;
    if (mm_map(&p->mem->mm, USER_SYSPAGE, syspage_addr(), MM_R | MM_KEEP)) goto out;
    for (const uint8_t *f = __fonts_start; f < __fonts_end; f += PAGE_SIZE)
        if (mm_map(&p->mem->mm, USER_FONT_BASE + (uint64_t)(f - __fonts_start), (void *)(uintptr_t)f, MM_R | MM_KEEP)) goto out;
    if (!atlas_map(p)) goto out;
    *sp = build_stack(p, argc, argv, plan, interp_base, extra, envp);
    *pc = entry;
    if (*sp) r = 0;
out:
    kfree(plan);
    kfree(script);
    img_close(&im, &p->mem->loading[0]);
    return r;
}

bool proc_take_identity(struct proc *p, const struct proc_start *st)
{
    strlcpy(p->app_id, st->as_app, sizeof(p->app_id));
    if (st->as_manifest_len) {                              /* the caller's may be in its heap block: our own copy */
        uint8_t *m = kmalloc_owner(st->as_manifest_len, OWNER_KERNEL);
        if (!m) return false;
        memcpy(m, st->as_manifest, st->as_manifest_len);
        p->manifest = m;
        p->manifest_owned = true;
        p->manifest_len = st->as_manifest_len;
    }
    p->of_caller = true;
    return true;
}

int exec_load(struct proc *p, const char *path, int argc, char **argv, char **envp, uint64_t *pc, uint64_t *sp)
{
    return load_program(p, path, argc, argv, NULL, envp, pc, sp);
}

int proc_exec(const char *name, int argc, char **argv)
{
    int r = proc_exec_start(name, argc, argv, NULL);
    task_exit_reopen(current_task);             /* the caller goes on: what ends this task is not yet known */
    return r;
}

int proc_exec_start(const char *name, int argc, char **argv, const struct proc_start *st)
{
    PATH_BUF(path);
    struct task *t = current_task;
    size_t arg_bytes = 0;
    if (argc < 0 || argc > PROC_ARGS_MAX) return -C3_E2BIG;
    for (int i = 0; i < argc; i++) arg_bytes += strlen(argv[i]) + 1;
    if (arg_bytes > PROC_ARGS_BYTES) return -C3_E2BIG;         /* never cut silently: the program would misbehave */
    if (!path) return -C3_ENOMEM;
    if (!proc_resolve(name, path, VPATH_MAX)) return -C3_ENOENT;
    if (!load_allowed(path, st)) return -C3_EACCES;
    uint16_t dev = devmark_candidate();         /* before the task changes its user or loses its last process */
    if (st) { int e = start_task(st); if (e) return e; }
    heap_set_owner(path, heap_caller());        /* the task may have become another owner */
    if (t->proc) proc_destroy(t);               /* a task that ran a process before (a background script) */

    int r = -C3_ENOMEM;
    task_nokill_enter();                        /* no kill while the process is not yet where the reaper finds it */
    struct proc *p = kmalloc_owner(sizeof(*p), OWNER_KERNEL);
    if (p) {
        memset(p, 0, sizeof(*p));
        p->fd_slots = PROC_FD_CHUNK;
        p->fd_limit = PROC_FD_SOFT;
        p->fd_hard = PROC_FD_MAX;
        p->pid = t->id;
        p->first.task = t;
        rmutex_init(&p->pos_lock);
        if (!(p->mem = pmem_new(p->pid))) { kfree(p); p = NULL; }
    }
    if (p) {                                    /* from here on proc_destroy() cleans up */
        irq_state_t f = arch_irq_save();
        t->thread = &p->first;
        t->proc = p;
        arch_irq_restore(f);
    }
    task_nokill_leave();
    if (!p) return r;
    if (st && st->fds) {                        /* the references move into the table; a kill that had to wait */
        proc_fds_start(p, st->fds);             /* for this (proc_spawn) is carried out now */
        st->fds->count = -1;
        task_nokill_leave();
    }
    if (st) {
        p->app_task = st->app_task;
        if (st->as_app && !proc_take_identity(p, st)) { r = -C3_ENOMEM; goto out_proc; }
        p->mem->mem_max = st->mem_max;
        p->no_window = st->no_window;
        p->over_win = st->over_win;
        proc_restrict(p, st->restrict_level);
        p->deny = st->deny;
        p->no_gpu = st->no_gpu;
        if (st->label && strlen(st->label) < sizeof(p->label) && valid_id(st->label))
            strlcpy(p->label, st->label, sizeof(p->label));
    }

    uint64_t entry = 0, sp = 0;
    p->uid = t->uid;
    p->gid = t->gid;
    p->composer = st && st->composer;           /* before the loader: the role decides what it is given */
    p->developer = dev && dev == t->uid;        /* the loader's input; it says in the end whether it stays */
    r = load_program(p, path, argc, argv, st ? st->env : NULL, st ? st->envp : NULL, &entry, &sp);
    if (r) goto out_proc;
    path_buf_put(path);                         /* not kept for as long as the program runs */
    path = NULL;
    r = -C3_ENOMEM;
    if (!arch_thread_init(&p->first)) goto out_proc;
    if (!st || !st->fds) proc_fds_init(p);
    if (st && (r = start_stdio(p, st)) < 0) goto out_proc;
    if (!p->outside_loader) {                       /* that one gets no record: every permission is refused */
        if (!p->restrict_level) perm_proc_start(p);  /* it never asks the sandbox for anything */
        if (perm_jit_allowed(p)) p->code |= CODE_JIT;
    }

    long code = proc_user_run(p, entry, sp);        /* returns when the process ends */
    sysupdate_ended(p, code);
    proc_destroy(t);
    task_exit_note(t, (int)(code & 0xff), EXIT_NORMAL, 0);      /* unless a fault or a kill recorded it before */
    return (int)(code & 0xff);

out_proc:
    proc_destroy(t);
    return r;
}

/* ---- a process in a task of its own (proc_spawn) ---- */
struct spawn_job {                      /* all the new task needs, in one heap block that becomes its own */
    struct proc_start st;
    struct proc_handover fds;           /* count -1: moved into the process */
    const char *name;
    int    argc;
    char **argv;
    char  *text;                        /* where the next string is copied to */
};

static size_t len_of(const char *s) { return s ? strlen(s) + 1 : 0; }

static char *job_keep(struct spawn_job *j, const char *s)
{
    if (!s) return NULL;
    char *d = j->text;
    size_t n = strlen(s) + 1;
    memcpy(d, s, n);
    j->text += n;
    return d;
}

static void spawn_task(void *arg)
{
    struct spawn_job *j = arg;
    int r = proc_exec_start(j->name, j->argc, j->argv, &j->st);
    if (j->st.fds && j->fds.count >= 0) {       /* it failed before the process took its descriptors */
        proc_handover_release(&j->fds);
        task_nokill_leave();
    }
    if (r < 0) {                        /* it never became a process: say so, as a shell would */
        kprintf("[proc] %s: cannot start (error %d)\n", j->name, -r);
        task_exit_note(current_task, -r, EXIT_NOSTART, 0);
    }
}

int proc_spawn(const char *name, int argc, char **argv, const struct proc_start *st, struct tty *tty, uint32_t *serial)
{
    PATH_BUF(path);
    if (argc < 1) return -C3_EINVAL;
    if (argc > PROC_ARGS_MAX) return -C3_E2BIG;
    size_t args = 0, other = len_of(name);
    for (int i = 0; i < argc; i++) args += len_of(argv[i]);
    if (args > PROC_ARGS_BYTES) return -C3_E2BIG;
    int envc = 0;
    while (st && st->envp && st->envp[envc]) other += len_of(st->envp[envc++]);
    if (envc > C3_SPAWN_ENVC) return -C3_E2BIG;
    if (st) {
        for (int i = 0; i < 3; i++) other += len_of(st->stdio[i]);
        for (int i = 0; i < PROC_START_ENV; i++) other += len_of(st->env[i]);
        other += len_of(st->cwd) + len_of(st->label);
    }
    if (other > C3_SPAWN_ENVB + 5 * VPATH_MAX) return -C3_E2BIG;
    size_t identity = st && st->as_app ? len_of(st->as_app) + st->as_manifest_len : 0;
    if (!path) return -C3_ENOMEM;
    if (!proc_resolve(name, path, VPATH_MAX)) return -C3_ENOENT;
    if (!load_allowed(path, st)) return -C3_EACCES;

    size_t vectors = ((size_t)argc + 1 + (size_t)envc + 1) * sizeof(char *);
    struct spawn_job *j = kmalloc_owner(sizeof(*j) + vectors + args + other + identity, OWNER_KERNEL);
    if (!j) return -C3_ENOMEM;
    memset(j, 0, sizeof(*j) + vectors);
    char **vec = (char **)(j + 1);
    j->text = (char *)(j + 1) + vectors;
    j->argv = vec;
    j->argc = argc;
    j->st.uid = j->st.gid = -1;
    if (st) {
        j->st = *st;
        for (int i = 0; i < 3; i++) j->st.stdio[i] = job_keep(j, st->stdio[i]);
        for (int i = 0; i < PROC_START_ENV; i++) j->st.env[i] = job_keep(j, st->env[i]);
        j->st.cwd = job_keep(j, st->cwd);
        j->st.label = job_keep(j, st->label);
        if (st->envp) {
            j->st.envp = vec + argc + 1;
            for (int i = 0; i < envc; i++) j->st.envp[i] = job_keep(j, st->envp[i]);
        }
        if (st->fds) { j->fds = *st->fds; j->st.fds = &j->fds; }
    }
    j->name = job_keep(j, name);
    if (identity) {
        j->st.as_app = job_keep(j, st->as_app);
        if (st->as_manifest_len) memcpy(j->text, st->as_manifest, st->as_manifest_len);
        j->st.as_manifest = (const uint8_t *)j->text;
        j->text += st->as_manifest_len;
    }
    for (int i = 0; i < argc; i++) j->argv[i] = job_keep(j, argv[i]);

    const char *base = strrchr(name, '/');
    uint16_t dev = devmark_candidate();
    task_make_room();                   /* now: task_create() does not collect with interrupts masked */
    irq_state_t f = arch_irq_save();    /* the task must not run, and end, before the job is its own */
    const struct proc *by = proc_current();     /* NULL when the kernel starts it */
    uint32_t maker = proc_maker_of(by);
    /* a group to join is looked at in the same step as the child is made: it cannot go in between */
    bool joinable = !st || st->group <= 0 || pgrp_may_join(st->group);
    int pid = !joinable || !proc_may_make(by, maker) ? -1 :
              task_create(base ? base + 1 : name, spawn_task, j, PROC_KSTACK,
                          st && st->composer ? PRIO_MAX : 2, tty);     /* the composer: the display server's level */
    if (pid >= 0) {
        tasks[pid].maker = maker;
        if (st && st->group) tasks[pid].pgrp = (uint8_t)(st->group < 0 ? pid : st->group);
        heap_set_owner(j, pid);         /* freed with the task, also when it is killed */
        if (serial) *serial = tasks[pid].serial;
        if (j->st.fds) tasks[pid].nokill = 1;   /* it holds references: no kill before the process has them */
        if (j->st.child) task_child_adopt(pid);
        tasks[pid].dev_uid = dev;       /* the developer mark is handed on here, not by task_create() */
    }
    arch_irq_restore(f);
    if (pid < 0) { kfree(j); return joinable ? -C3_EAGAIN : -C3_EPERM; }
    return pid;
}

/* ---- the shell's side: programs are commands ---- */

static int exec_main(int argc, char **argv)
{
    /* proc_exec() with the shell's exported variables */
    struct proc_start st = { .uid = -1, .gid = -1, .envp = current_task->envp };
    int r = proc_exec_start(argv[0], argc, argv, &st);
    task_exit_reopen(current_task);             /* the caller goes on, as after proc_exec() */
    if (r == -C3_ENOEXEC) printf("%s: not a MeoOS program\n", argv[0]);
    else if (r == -C3_ENOMEM) printf("%s: out of memory\n", argv[0]);
    else if (r == -C3_E2BIG) printf("%s: argument list too long\n", argv[0]);
    else if (r < 0) printf("%s: cannot start (error %d)\n", argv[0], -r);
    return r < 0 ? 126 : r;
}

static int read_image(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    return sysimg_read(ctx, off, buf, n) ? -1 : 0;     /* its memory may be the page pool's by now */
}

bool proc_single_instance(const char *name)
{
    PATH_BUF(path);
    struct sbx_manifest m;
    if (strchr(name, '/') || shell_find_cmd(name) || !path || !proc_resolve(name, path, VPATH_MAX)) return false;
    const struct sysapp *sa = sysimg_find(name);
    /* an installed app: what was read when it was installed or at boot; this runs in the display server */
    if (!sa) return !sbx_multi_instance(name);
    int r = SBX_E_FILE;                     /* a system app is in the kernel image */
    uint8_t *scratch = kmalloc(SBX_NOTE_SEGMENT_MAX);
    if (scratch) r = sbx_elf_manifest(read_image, (void *)sa, scratch, SBX_NOTE_SEGMENT_MAX, &m);
    kfree(scratch);
    return r || !(m.flags & SBX_FLAG_MULTI_INSTANCE);
}

bool proc_package_program(const char *word, size_t len, char id[32], bool *single)
{
    static const char dir[] = "/data/apps/", file[] = "/app.elf";
    size_t d = sizeof(dir) - 1, f = sizeof(file) - 1;
    if (len <= d + f || len - d - f > 31 || strncmp(word, dir, d) || strncmp(word + len - f, file, f)) return false;
    memcpy(id, word + d, len - d - f);
    id[len - d - f] = 0;
    /* a system app of the same id (a system update can bring one) has the windows of that name: not this app's */
    if (!valid_id(id) || sysimg_find(id)) return false;
    *single = !sbx_multi_instance(id);
    return true;
}

/* Called by the shell for a word that is not a built-in command */
bool proc_cmd_lookup(const char *name, struct pkg_cmd *out)
{
    PATH_BUF(path);
    if (!path || !proc_resolve(name, path, VPATH_MAX)) return false;
    memset(out, 0, sizeof(*out));
    const char *base = strrchr(name, '/');
    strlcpy(out->h.name, base ? base + 1 : name, sizeof(out->h.name));
    out->cmd.name = out->h.name;
    out->cmd.usage = "";
    out->cmd.help = "program";
    out->cmd.stack = PROC_KSTACK;
    out->cmd.flags = CMD_PROCESS;
    out->cmd.main = exec_main;
    return true;
}
