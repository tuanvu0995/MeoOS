/* pkg: install, list and remove apps that come as signed .c3pkg files (docs/packages/packages.md) */
#include "c3os.h"
#include "session.h"
#include "shell.h"
#include "pkg.h"
#include "pathbuf.h"
#include "proc.h"
#include "sysapp.h"
#include "vfs.h"

static void show(const struct pkg_info *p)
{
    printf("  id        %s\n  name      %s\n  version   %s\n  size      %u bytes\n", p->id, p->name[0] ? p->name : p->id, p->version, (unsigned)p->size);
    if (!p->key[0]) printf("  part of the system\n");
    else printf("  signed by %s (%s)\n", p->key, p->vendor ? "system vendor" : "third party");
    char ids[PKG_MAX_APPS][PKG_ID_MAX];
    if (!p->library) {
        int libs = pkg_dependencies(p->id, ids, PKG_DEPS_MAX);        /* only those that satisfy it */
        for (int i = 0; i < libs; i++) printf("  library   %s\n", ids[i]);
        return;
    }
    int n = pkg_users(p->id, ids, PKG_MAX_APPS);
    printf("  shared library, used by:%s", n ? "" : " no app");
    for (int i = 0; i < n; i++) printf(" %s", ids[i]);
    printf("\n");
}

/* "<what> Name (id), Name (id)": the apps that stand in the way; nothing for none */
static void print_needed(const char *what, char ids[][PKG_ID_MAX], int n)
{
    struct pkg_info a;
    if (!n) return;
    printf("%s", what);
    for (int i = 0; i < n; i++)
        printf("%s %s (%s)", i ? "," : "", pkg_info(ids[i], &a) ? ids[i] : a.name, ids[i]);
    printf("\n");
}

/* Megabytes, rounded up: what the disk messages speak in */
static unsigned mb(uint64_t bytes) { return (unsigned)((bytes + (1u << 20) - 1) >> 20); }

static int fail(const char *what, int err)
{
    printf("pkg: %s: %s%s\n", what, pkg_strerror(err), err == PKG_E_DOWNGRADE ? " (use --force to go back)" : "");
    return 1;
}

/* A system app is changed only with an administrator's approval when a program may be asking: on a program's
 * terminal, so also for a person typing there. The console and a service need root alone. */
static bool approved(const char *target)
{
    return !pkg_asked_by_program() || shell_ask_admin(current_task->tty, SESSION_ADMIN_UPDATE_INSTALL, target);
}

/* On a program's terminal somebody other than root installs or removes an app with an administrator's approval
 * of exactly that (pkg_take_consent(), pkg_remove()): asked here, in the task that then does it, as a program
 * asks in a dialog. Elsewhere the kernel refuses them. */
static bool user_approved(const char *action, const char *target)
{
    return !current_task->uid || !pkg_asked_by_program() || shell_ask_admin(current_task->tty, action, target);
}

/* Install in the background job and show how far it is, in percent on one line, for a package of a megabyte or
 * more. The job opens the file again: with the whole path. */
static int install_shown(const char *path, unsigned flags, struct pkg_info *out)
{
    PATH_BUF(abs);
    if (!abs || vfs_resolve(path, abs)) return PKG_E_IO;
    int r = pkg_start(abs, flags);
    if (r) return r;
    struct pkg_progress p;
    unsigned shown = 0;
    for (pkg_progress(&p, NULL); p.state == PKG_JOB_RUNNING; pkg_progress(&p, NULL)) {
        unsigned percent = p.total ? (unsigned)((uint64_t)p.done * 100 / p.total) : 0;
        if (p.total >= (1u << 20) && percent > shown) printf("\rinstalling %u%%", shown = percent);
        sleep_ms(50);
    }
    if (shown) printf("\n");
    *out = p.info;
    return p.state == PKG_JOB_DONE ? p.err : PKG_E_IO;
}

/* What needs the network or a repository's list is the Software app's (rust/software/src/cli.rs): it answers to
 * "pkg" too, and gets these words as they are */
static int repo_cmd(int argc, char **argv)
{
    struct pkg_cmd prog;
    if (!proc_cmd_lookup("pkg", &prog)) {
        printf("pkg: the Software app is not on this system\n");
        return 1;
    }
    return prog.cmd.main(argc, argv);
}

/* The system apps that run another version than the image's */
static void list_updated(void)
{
    struct pkg_info p;
    const char *id;
    for (int i = 0; (id = sysapp_id_at(i)) != NULL; i++) {
        uint32_t factory, running;
        if (pkg_sysapp_versions(id, &factory, &running) || !running || running == factory || pkg_info(id, &p)) continue;
        printf("%-24s %-10s %8u  %s (system app, updated)\n", p.id, p.version, (unsigned)p.size, p.name);
    }
}

APP_STACK(pkg, "install [--force] <file> | install <id> [<repository>] | verify <file> | list | info <id> | "
          "remove <id> [--purge] | revert <id> | refresh | search [<text>] | repo [add <address> | remove <name>] | "
          "driver [install <name> | remove <name>] | firmware [install <file> [<name>] | remove <name>] | codecs [install <folder> | remove] | keys",
          "apps installed from signed packages and repositories", 16384)
{
    struct pkg_info p;
    struct vstat st;
    const char *cmd = argc > 1 ? argv[1] : "";
    const char *arg = NULL;
    unsigned flags = 0;
    if (!strcmp(cmd, "refresh") || !strcmp(cmd, "search") || !strcmp(cmd, "repo") || !strcmp(cmd, "driver") ||
        !strcmp(cmd, "firmware") ||
        (!strcmp(cmd, "install") && argc > 2 && argv[2][0] != '-' && !strchr(argv[2], '/') && !strstr(argv[2], ".c3pkg") &&
         vfs_stat(argv[2], &st)))
        return repo_cmd(argc, argv);
    if (!strcmp(cmd, "codecs")) {                  /* [install <folder> | remove], nothing: what is there */
        const char *what = argc > 2 ? argv[2] : "";
        if (!strcmp(what, "install") && argc == 4) {
            int r = pkg_codecs_commit(argv[3]);
            if (r) return fail("codecs", r);
        } else if (!strcmp(what, "remove") && argc == 3) {
            int r = pkg_codecs_remove();
            if (r) return fail("codecs", r);
        } else if (argc != 2) {
            return USAGE;
        }
        struct pkg_codecs c;
        pkg_codecs_state(&c);
        printf("installed: %s\noffered:   %s\n", c.installed[0] ? c.installed : "no",
               c.listed[0] ? c.listed : "not for this computer");
        return 0;
    }
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--force")) flags |= PKG_F_FORCE;
        else if (!strcmp(argv[i], "--purge")) flags |= PKG_F_PURGE;
        else if (!arg) arg = argv[i];
        else return USAGE;
    }
    if (!strcmp(cmd, "list") && !arg) {
        int n = 0;
        for (; pkg_list(n, &p) == PKG_OK; n++)
            printf("%-24s %-10s %8u  %s%s\n", p.id, p.version, (unsigned)p.size, p.name, p.library ? " (library)" : "");
        if (!n) printf("no apps installed\n");
        list_updated();
        int d = vfs_opendir(PKG_LANG_DIR);                      /* data packages are not apps: listed after them */
        struct vdirent de;
        while (d >= 0 && vfs_readdir(d, &de) == 1)
            if (de.type == VT_DIR && pkg_id_language(de.name) && !pkg_info(de.name, &p))
                printf("%-24s %-10s %8u  %s (language)\n", p.id, p.version, (unsigned)p.size, p.name);
        if (d >= 0) vfs_close(d);
        return 0;
    }
    if (!strcmp(cmd, "keys") && !arg) {
        for (int i = 0; i < pkg_key_count; i++) {
            char fp[17];
            pkg_key_fingerprint(pkg_keys[i].pub, fp);
            printf("%s  %-13s  %s\n", fp, pkg_keys[i].vendor ? "system vendor" : "third party", pkg_keys[i].label);
        }
        return 0;
    }
    if (!arg) return USAGE;
    if (!strcmp(cmd, "info")) {
        int r = pkg_info(arg, &p);
        if (r) return fail(arg, r);
        show(&p);
        return 0;
    }
    if (!strcmp(cmd, "install") || !strcmp(cmd, "verify")) {
        bool verify = cmd[0] == 'v';
        uint32_t t0 = millis();
        memset(&p, 0, sizeof(p));
        struct pkg_plan plan;                       /* from the headers: what else comes, and what it takes */
        int planned = pkg_plan(arg, &plan);
        if (planned == PKG_OK && plan.lib.id[0])
            printf("%s needs %s %s: %u MB, %u MB with the app\n", plan.app.id, plan.lib.id, plan.lib.version,
                   mb(plan.lib.size), mb((uint64_t)plan.lib.size + plan.app.size));
        if (planned == PKG_E_SPACE)
            printf("pkg: %u MB of free disk space are needed, %u MB are free\n", mb(plan.need), mb(plan.avail));
        char target[PKG_TARGET_LEN];
        bool system = !verify && pkg_file_system_target(arg, target);
        if (system || (!verify && current_task->uid)) {
            /* a package that would be refused is refused before the password */
            int r = pkg_install(arg, PKG_F_VERIFY_ONLY | flags, &p, NULL);
            if (r) return fail(p.id[0] ? p.id : arg, r);
        }
        if (system && !approved(target)) return 1;
        if (!system && !verify && current_task->uid) {
            char local[PKG_FILE_TARGET_LEN];
            uint8_t digest[32];
            if (!pkg_file_local_target(arg, local, digest)) return fail(arg, PKG_E_IO);
            if (!user_approved("pkg-install", local)) return 1;
        }
        int r = verify ? pkg_install(arg, PKG_F_VERIFY_ONLY | flags, &p, NULL) : install_shown(arg, flags, &p);
        if (r == PKG_E_DOWNGRADE && pkg_file_system_target(arg, target)) {     /* --force does nothing there */
            printf("pkg: %s: not newer than what was installed before\n", p.id);
            return 1;
        }
        if (r == PKG_E_NEEDED) {
            char ids[PKG_MAX_APPS][PKG_ID_MAX];
            print_needed("pkg: needed by:", ids, pkg_needed_by(arg, ids, PKG_MAX_APPS));
        }
        if (r) return fail(p.id[0] ? p.id : arg, r);
        printf("%s %s %s (%s) in %u ms\n", verify ? "valid:" : "installed", p.id, p.version, p.name, (unsigned)(millis() - t0));
        if (verify) show(&p);
        return 0;
    }
    if (!strcmp(cmd, "revert")) {                   /* a system app: back to the image's copy */
        char target[PKG_TARGET_LEN];
        uint32_t factory, running;
        int r = pkg_sysapp_versions(arg, &factory, &running);      /* not such an app: no password first */
        if (r) return fail(arg, r);
        pkg_revert_target(arg, target);
        if (!approved(target)) return 1;
        r = pkg_system_revert(arg);
        /* the general texts of these two speak of installed packages and of --force */
        if (r == PKG_E_NOTFOUND || r == PKG_E_DOWNGRADE) {
            printf("pkg: %s: %s\n", arg, r == PKG_E_NOTFOUND ? "there is no update to remove" :
                   "the system's version is too old to be safe, so the update stays");
            return 1;
        }
        if (r) return fail(arg, r);
        printf("%s: back to the version that came with the system\n", arg);
        return 0;
    }
    if (!strcmp(cmd, "remove")) {
        char target[PKG_FILE_TARGET_LEN];
        if (current_task->uid) {
            if (!pkg_local_remove_target(arg, flags, target)) return fail(arg, PKG_E_NOTFOUND);
            if (!user_approved("pkg-remove", target)) return 1;
        }
        int r = pkg_remove(arg, flags);
        if (r == PKG_E_NEEDED) {
            char ids[PKG_MAX_APPS][PKG_ID_MAX];
            char what[PKG_ID_MAX + 24];
            ksnprintf(what, sizeof(what), "pkg: %s is needed by:", arg);
            print_needed(what, ids, pkg_users(arg, ids, PKG_MAX_APPS));
        }
        if (r) return fail(arg, r);
        printf("removed %s%s\n", arg, flags & PKG_F_PURGE ? " and its data" : "");
        return 0;
    }
    return USAGE;
}
