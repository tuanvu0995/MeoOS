/* Host test of the key login of net/sshd_auth.c: a symbolic link anywhere on the way to authorized_keys gives
 * no login (docs/system/links-design.md section 5). */
#include <stdarg.h>
#include "sshd_auth.h"
#include "ssh.h"
#include "vfs.h"
#include "pathbuf.h"
#include "test.h"

static const char *const way[] = { "/home/ann", "/home/ann/.ssh", "/home/ann/.ssh/authorized_keys" };
static int link_at = -1;                        /* which of `way` is a link */
static char logged[256];

int vfs_stat(const char *path, struct vstat *st)
{
    for (int i = 0; i < 3; i++) {
        if (strcmp(path, way[i])) continue;
        memset(st, 0, sizeof(*st));
        st->type = i == link_at ? VT_LINK : i == 2 ? VT_FILE : VT_DIR;
        st->uid = 1000;
        st->mode = i == link_at ? 0777 : i == 2 ? 0600 : 0700;
        return 0;
    }
    return VE_NOENT;
}

static int unread = 1;
int vfs_open(const char *path, int flags) { unread = 1; return link_at == 2 ? VE_LOOP : 3; }
int vfs_read(int fd, void *buf, uint32_t n)
{
    static const char line[] = "key\n";
    if (!unread) return 0;
    unread = 0;
    memcpy(buf, line, sizeof(line) - 1);
    return (int)sizeof(line) - 1;
}
int vfs_close(int fd) { return 0; }
int vfs_write(int fd, const void *buf, uint32_t n) { return (int)n; }
int vfs_mkdir(const char *path) { return 0; }
int vfs_chmod(const char *path, uint16_t mode) { return 0; }

int user_by_name(const char *name, struct user *out)
{
    if (strcmp(name, "ann")) return VE_NOENT;
    *out = (struct user){ "ann", 1000, 1000, "/home/ann" };
    return 0;
}
int user_check_password(const char *name, const char *password) { return PW_NOUSER; }
void user_check_dummy(const char *password) { }
bool ssh_key_parse_line(const char *line, uint8_t pk[32]) { memset(pk, 7, 32); return !strcmp(line, "key"); }

int kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    return 0;
}

bool parse_u32(const char *s, uint32_t *out) { return false; }
/* the buffers of include/pathbuf.h, which the kernel takes from its heap */
char *path_buf_get(void) { return malloc(VPATH_MAX); }
void path_buf_put(char *buf) { free(buf); }

int main(void)
{
    uint8_t key[32];
    struct user u;
    memset(key, 7, sizeof(key));
    SECTION("plain folders and file");
    CHECK(sshd_auth_pubkey("ann", key, &u) && u.uid == 1000);
    SECTION("a link on the way gives no login");
    for (link_at = 0; link_at < 3; link_at++) {
        logged[0] = 0;
        CHECK(!sshd_auth_pubkey("ann", key, &u));
        CHECK(strstr(logged, "symbolic link") && strstr(logged, way[link_at]));
    }
    return test_end("test_sshd_keys");
}
