/* du: disk usage */
#include "c3os.h"
#include "cmdio.h"
#include "pathbuf.h"

#define MAXDEPTH 12

/* A directory below MAXDEPTH levels is not entered: the command says so and returns 1, never a silent cut */
static int too_deep(const char *cmd, const char *path)
{
    printf("%s: %s: directories nested too deeply (max %d levels), not entered\n", cmd, path, MAXDEPTH);
    return 1;
}

static uint64_t du_in(const char *path, int depth, int show, int *rc)
{
    struct vstat st;
    if (vfs_stat(path, &st) < 0) return 0;
    uint64_t total = st.size;
    if (st.type == VT_DIR && depth >= MAXDEPTH) *rc = too_deep("du", path);
    else if (st.type == VT_DIR) {
        int fd = vfs_opendir(path);
        static struct vdirent de[MAXDEPTH];
        while (fd >= 0 && vfs_readdir(fd, &de[depth]) > 0) {
            if (!strcmp(de[depth].name, ".") || !strcmp(de[depth].name, "..")) continue;
            PATH_BUF(sub);
            if (!sub) { *rc = 1; break; }
            ksnprintf(sub, VPATH_MAX, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", de[depth].name);
            total += du_in(sub, depth + 1, show, rc);
        }
        if (fd >= 0) vfs_close(fd);
    }
    if (show && st.type == VT_DIR) printf("%8llu  %s\n", (unsigned long long)((total + 1023) / 1024), path);
    return total;
}

APP(du, "[-s] [path]", "disk usage in KB (directories recursively)")
{
    int summary = 0;
    const char *path = ".";
    for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "-s")) summary = 1; else path = argv[i]; }
    PATH_BUF(abs);
    if (!abs) return 1;
    if (sh_path(path, false, abs) < 0) { printf("du: bad path\n"); return 1; }
    int rc = 0;
    uint64_t t = du_in(abs, 0, !summary, &rc);
    if (summary) printf("%8llu  %s\n", (unsigned long long)((t + 1023) / 1024), abs);
    return rc;
}
