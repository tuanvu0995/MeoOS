/* What is recorded about an installed package (pkg.info), and what that says about shared libraries: who needs
 * one, and whether what is installed satisfies an app (include/pkg.h; docs/packages/packages.md, "Dependencies"). Reads
 * only root-owned files and takes no lock: the installer (kernel/pkg.c) holds its own, and pkg_dependencies() may
 * be asked by anybody. */
#include "kernel.h"
#include "vfs.h"
#include "pathbuf.h"
#include "pkg.h"
#include "pkg_internal.h"

#define INFO_BYTES 768                      /* of pkg.info, the NUL included */

/* ---- pkg.info: "key=value" lines written at install, so listing never opens a package or an ELF ---- */
int pkg_write_meta(const char *dir, const struct pkg_meta *m)
{
    const struct pkg_info *in = &m->info;
    char text[INFO_BYTES];
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    ksnprintf(path, VPATH_MAX, "%s/%s", dir, PKG_INFO_NAME);
    int n = ksnprintf(text, sizeof(text), "id=%s\nname=%s\nversion=%s\nvcode=%u\nsize=%u\nkey=%s\nglyph=%s\ncolor=%06x\nicon=%u\nvendor=%u\n",
                      in->id, in->name, in->version, (unsigned)in->vcode, (unsigned)in->size, in->key, in->glyph, (unsigned)in->color,
                      (unsigned)in->icon, (unsigned)in->vendor);
    if (m->has_signer) {                    /* "key=" above is its short form, for people */
        char hex[65];
        pkg_key_hex(m->signer, hex);
        n += ksnprintf(text + n, sizeof(text) - (size_t)n, "signer=%s\n", hex);
    }
    if (m->command_line) n += ksnprintf(text + n, sizeof(text) - (size_t)n, "cli=1\n");
    if (m->repo[0]) n += ksnprintf(text + n, sizeof(text) - (size_t)n, "repo=%s\n", m->repo);
    if (m->deps.abi) n += ksnprintf(text + n, sizeof(text) - (size_t)n, "library=%u\nauto=%u\n", m->deps.abi, m->automatic);
    for (int i = 0; i < m->deps.n; i++)
        n += ksnprintf(text + n, sizeof(text) - (size_t)n, "dep=%s %u %u\n", m->deps.on[i].id, m->deps.on[i].abi,
                       (unsigned)m->deps.on[i].min_vcode);
    int fd = vfs_open(path, VO_WRITE | VO_CREAT | VO_TRUNC);
    if (fd < 0) return PKG_E_IO;
    int r = vfs_write(fd, text, (uint32_t)n) == n ? 0 : PKG_E_IO;
    if (vfs_close(fd) < 0 && !r) r = PKG_E_IO;
    return r;
}

static uint32_t parse_num(const char *s, int base)
{
    uint32_t v = 0;
    for (; *s; s++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : 99;
        if (d >= base) break;
        v = v * (uint32_t)base + (uint32_t)d;
    }
    return v;
}

void pkg_key_hex(const uint8_t key[32], char out[65])
{
    for (int i = 0; i < 32; i++) ksnprintf(out + 2 * i, 3, "%02x", key[i]);
}

bool pkg_key_parse(const char *hex, uint8_t key[32])
{
    if (strlen(hex) < 64) return false;
    for (int i = 0; i < 64; i++) {
        int d = hex[i] >= '0' && hex[i] <= '9' ? hex[i] - '0' : hex[i] >= 'a' && hex[i] <= 'f' ? hex[i] - 'a' + 10 : -1;
        if (d < 0) return false;
        key[i / 2] = (uint8_t)(i & 1 ? key[i / 2] | d : d << 4);
    }
    return true;
}

static void parse_dep(char *v, struct pkg_deps *deps)
{
    char *abi = strchr(v, ' '), *min = abi ? strchr(abi + 1, ' ') : NULL;
    if (!min || deps->n == PKG_DEPS_MAX) return;
    *abi = 0;
    struct pkg_dep *d = &deps->on[deps->n++];
    strlcpy(d->id, v, sizeof(d->id));
    d->abi = (uint16_t)parse_num(abi + 1, 10);
    d->min_vcode = parse_num(min + 1, 10);
}

int pkg_read_meta(const char *id, struct pkg_meta *m) { return pkg_read_meta_at(id, id, m); }

int pkg_read_meta_at(const char *folder, const char *id, struct pkg_meta *m)
{
    char text[INFO_BYTES];
    PATH_BUF(path);
    if (!path) return PKG_E_NOMEM;
    struct pkg_info *out = &m->info;
    ksnprintf(path, VPATH_MAX, "%s/%s/%s", pkg_id_language(id) ? PKG_LANG_DIR : PKG_APPS_DIR, folder, PKG_INFO_NAME);
    int fd = vfs_open(path, VO_READ);
    if (fd < 0) return PKG_E_NOTFOUND;
    int n = vfs_read(fd, text, sizeof(text) - 1);
    vfs_close(fd);
    if (n <= 0) return PKG_E_NOTFOUND;
    text[n] = 0;
    memset(m, 0, sizeof(*m));
    for (char *line = text; *line; ) {
        char *end = line + strcspn(line, "\n"), *next = *end ? end + 1 : end;
        *end = 0;
        char *v = strchr(line, '=');
        if (v) {
            *v++ = 0;
            if (!strcmp(line, "id")) strlcpy(out->id, v, sizeof(out->id));
            else if (!strcmp(line, "name")) strlcpy(out->name, v, sizeof(out->name));
            else if (!strcmp(line, "version")) strlcpy(out->version, v, sizeof(out->version));
            else if (!strcmp(line, "glyph")) strlcpy(out->glyph, v, sizeof(out->glyph));
            else if (!strcmp(line, "key")) strlcpy(out->key, v, sizeof(out->key));
            else if (!strcmp(line, "vcode")) out->vcode = parse_num(v, 10);
            else if (!strcmp(line, "size")) out->size = parse_num(v, 10);
            else if (!strcmp(line, "color")) out->color = parse_num(v, 16);
            else if (!strcmp(line, "icon")) out->icon = parse_num(v, 10) != 0;
            else if (!strcmp(line, "vendor")) out->vendor = parse_num(v, 10) != 0;
            else if (!strcmp(line, "library")) { m->deps.abi = (uint16_t)parse_num(v, 10); out->library = m->deps.abi != 0; }
            else if (!strcmp(line, "cli")) m->command_line = parse_num(v, 10) != 0;
            else if (!strcmp(line, "auto")) m->automatic = parse_num(v, 10) != 0;
            else if (!strcmp(line, "dep")) parse_dep(v, &m->deps);
            else if (!strcmp(line, "repo")) strlcpy(m->repo, v, sizeof(m->repo));
            else if (!strcmp(line, "signer")) m->has_signer = pkg_key_parse(v, m->signer);
        }
        line = next;
    }
    return strcmp(out->id, id) ? PKG_E_NOTFOUND : PKG_OK;       /* the directory name is the identity */
}

/* ---- who needs a library ---- */
static const struct pkg_dep *dep_on(const struct pkg_meta *m, const char *lib)
{
    for (int i = 0; i < m->deps.n; i++) if (!strcmp(m->deps.on[i].id, lib)) return &m->deps.on[i];
    return NULL;
}

/* Call fn for every installed package that lists library `lib`. False if the record of some package folder could
 * not be read: then nobody knows that the library is unused. */
bool pkg_each_user(const char *lib, void (*fn)(const struct pkg_meta *m, const struct pkg_dep *d, void *ctx), void *ctx)
{
    struct vdirent *de = kmalloc(sizeof(*de));
    struct pkg_meta *m = kmalloc(sizeof(*m));
    int d = de && m ? vfs_opendir(PKG_APPS_DIR) : -1, got = 0;
    bool all = d >= 0;
    while (d >= 0 && (got = vfs_readdir(d, de)) == 1) {
        if (de->type != VT_DIR || de->name[0] == '.' || !pkg_id_ok(de->name)) continue;
        if (pkg_read_meta(de->name, m)) { all = false; continue; }
        const struct pkg_dep *dep = dep_on(m, lib);
        if (dep) fn(m, dep, ctx);
    }
    if (got < 0) all = false;
    if (d >= 0) vfs_close(d);
    kfree(de); kfree(m);
    return all;
}

struct users { char (*ids)[PKG_ID_MAX]; int n, max; };

static void add_user(const struct pkg_meta *m, const struct pkg_dep *d, void *ctx)
{
    struct users *u = ctx;
    (void)d;
    if (u->n < u->max) strlcpy(u->ids[u->n++], m->info.id, PKG_ID_MAX);
}

int pkg_users(const char *id, char ids[][PKG_ID_MAX], int max)
{
    struct users u = { ids, 0, max };
    if (pkg_id_ok(id)) pkg_each_user(id, add_user, &u);
    return u.n;
}

/* Does the installed library satisfy what an app names? */
bool pkg_satisfies(const struct pkg_dep *d)
{
    struct pkg_meta m;
    return !pkg_name_taken(d->id) && !pkg_read_meta(d->id, &m) && m.deps.abi == d->abi && m.info.vcode >= d->min_vcode &&
           pkg_signer_is_vendor(d->id);
}

bool pkg_is_library(const char *id)
{
    struct pkg_meta m;
    return pkg_id_ok(id) && !pkg_name_taken(id) && !pkg_read_meta(id, &m) && m.deps.abi && pkg_signer_is_vendor(id);
}

int pkg_dependencies(const char *app_id, char ids[][PKG_ID_MAX], int max)
{
    struct pkg_meta m;
    PATH_BUF(dir);
    if (!dir) return PKG_E_IO;
    struct vstat st;
    if (!pkg_id_ok(app_id) || pkg_name_taken(app_id)) return 0;
    if (pkg_read_meta(app_id, &m)) {                        /* not installed, or installed and unreadable */
        ksnprintf(dir, VPATH_MAX, "%s/%s", PKG_APPS_DIR, app_id);
        return !vfs_stat(dir, &st) ? PKG_E_IO : 0;
    }
    int n = 0;
    for (int i = 0; i < m.deps.n && n < max; i++)
        if (pkg_satisfies(&m.deps.on[i])) strlcpy(ids[n++], m.deps.on[i].id, PKG_ID_MAX);
    return n;
}
