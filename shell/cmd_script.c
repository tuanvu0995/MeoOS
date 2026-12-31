/* Commands for scripts: test, true, false */
#include "cmdio.h"
#include "kernel.h"
#include "shell.h"
#include "vfs.h"

#define USAGE (-2)

static int cmd_true(struct tty *t, int argc, char **argv) { return 0; }
static int cmd_false(struct tty *t, int argc, char **argv) { return 1; }

/* ---- test / [ ---- */
static bool parse_int(const char *s, long *out)
{
    bool neg = *s == '-';
    if (neg || *s == '+') s++;
    if (!*s) return false;
    long v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10 + (*s - '0');
    }
    *out = neg ? -v : v;
    return true;
}

/* 0 = true, 1 = false, 2 = error */
static int test_expr(struct tty *t, int n, char **a)
{
    if (n == 0) return 1;
    if (n == 1) return a[0][0] ? 0 : 1;
    if (n == 2) {
        const char *op = a[0], *s = a[1];
        struct vstat st;
        if (!strcmp(op, "-n")) return s[0] ? 0 : 1;
        if (!strcmp(op, "-z")) return s[0] ? 1 : 0;
        if (!strcmp(op, "-L") || !strcmp(op, "-h")) return !sh_lstat(s, &st) && st.type == VT_LINK ? 0 : 1;
        if (!strcmp(op, "-e")) return sh_stat(s, &st) ? 1 : 0;
        if (!strcmp(op, "-f")) return !sh_stat(s, &st) && st.type == VT_FILE ? 0 : 1;
        if (!strcmp(op, "-d")) return !sh_stat(s, &st) && st.type == VT_DIR ? 0 : 1;
        if (!strcmp(op, "-s")) return !sh_stat(s, &st) && st.size > 0 ? 0 : 1;
        tprintf(t, "test: %s: unknown operator\n", op);
        return 2;
    }
    if (n == 3) {
        const char *x = a[0], *op = a[1], *y = a[2];
        if (!strcmp(op, "=") || !strcmp(op, "==")) return strcmp(x, y) ? 1 : 0;
        if (!strcmp(op, "!=")) return strcmp(x, y) ? 0 : 1;
        long l, r;
        static const char *const names[] = { "-eq", "-ne", "-lt", "-le", "-gt", "-ge" };
        for (int i = 0; i < 6; i++) {
            if (strcmp(op, names[i])) continue;
            if (!parse_int(x, &l) || !parse_int(y, &r)) { tputs(t, "test: integer expression expected\n"); return 2; }
            bool res = i == 0 ? l == r : i == 1 ? l != r : i == 2 ? l < r : i == 3 ? l <= r : i == 4 ? l > r : l >= r;
            return res ? 0 : 1;
        }
        tprintf(t, "test: %s: unknown operator\n", op);
        return 2;
    }
    tputs(t, "test: too many arguments\n");
    return 2;
}

static int cmd_test(struct tty *t, int argc, char **argv)
{
    int n = argc - 1;
    char **a = argv + 1;
    if (!strcmp(argv[0], "[")) {
        if (n < 1 || strcmp(a[n - 1], "]")) { tputs(t, "[: missing ]\n"); return 2; }
        n--;
    }
    bool neg = false;
    if (n > 0 && !strcmp(a[0], "!")) { neg = true; a++; n--; }
    int r = test_expr(t, n, a);
    return r == 2 ? 2 : neg ? !r : r;
}

const struct cmd script_cmds[] = {
    { "test",  "<expression>",       "check a condition: -e -f -d -s -n -z, = !=, -eq -ne -lt -le -gt -ge, !", cmd_test, 0 },
    { "[",     "<expression> ]",    "same as test", cmd_test, 0 },
    { "true",  "",                  "do nothing, successfully", cmd_true, 0 },
    { "false", "",                  "do nothing, unsuccessfully", cmd_false, 0 },
    { NULL, NULL, NULL, NULL, 0 }
};
