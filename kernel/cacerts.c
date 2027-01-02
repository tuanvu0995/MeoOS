/* /etc/ssl/certs/ca-certificates.crt: the system's root certificates for programs that bring their own TLS and
 * read PEM, such as GnuTLS. The file is the system's: every boot makes it equal to the copy in the running
 * image, so that an update or a rollback takes its certificates along and local changes do not stay.
 * c3https does not read it (rust/c3https/src/ca.rs). docs/network/https.md, "Root certificates". */
#include "cacerts.h"
#include "kernel.h"
#include "vfs.h"

#define PEM_PATH "/etc/ssl/certs/ca-certificates.crt"
#define PEM_NEW  PEM_PATH ".new"
#define CHUNK    4096u

extern const char ca_pem[], ca_pem_end[];

/* Is the file there, root's, writable by nobody else, and byte for byte the image's? */
static bool is_current(uint32_t len)
{
    struct vstat st;
    if (vfs_stat(PEM_PATH, &st) || st.type != VT_FILE || st.uid || st.gid || st.mode != 0644 || st.size != len)
        return false;
    char *buf = kmalloc(CHUNK);
    int fd = buf ? vfs_open(PEM_PATH, VO_READ) : VE_NOMEM;
    uint32_t at = 0;
    while (fd >= 0 && at < len) {
        int n = vfs_read(fd, buf, CHUNK);
        if (n <= 0 || (uint32_t)n > len - at || memcmp(buf, ca_pem + at, (size_t)n)) break;
        at += (uint32_t)n;
    }
    if (fd >= 0) vfs_close(fd);
    kfree(buf);
    return at == len;
}

/* A new file under another name, then renamed over the old one: a program never reads half of it */
static int install(uint32_t len)
{
    vfs_mkdir("/etc/ssl");                  /* VE_EXIST is fine; anything else shows below */
    vfs_mkdir("/etc/ssl/certs");
    vfs_remove(PEM_NEW);                    /* left by a power cut: it would keep its owner and mode */
    int fd = vfs_create(PEM_NEW, VO_WRITE | VO_CREAT | VO_EXCL, 0644);
    if (fd < 0) return fd;
    int r = vfs_write(fd, ca_pem, len);
    int c = vfs_close(fd);
    if (r >= 0) r = r == (int)len ? c : VE_NOSPC;
    if (!r) r = vfs_rename(PEM_NEW, PEM_PATH);
    if (r) vfs_remove(PEM_NEW);
    return r;
}

void cacerts_init(void)
{
    uint32_t len = (uint32_t)(ca_pem_end - ca_pem);
    if (!vfs_mounted() || is_current(len)) return;
    int r = install(len);
    if (r) kprintf("[cacerts] cannot write %s (error %d): programs that read it will refuse https\n", PEM_PATH, r);
}
