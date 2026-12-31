/* SSH library: packet fields (RFC 4251 section 5). See include/ssh.h. */
#include "kernel.h"
#include "ssh.h"

void ssh_put(struct ssh_buf *b, const void *data, int n)
{
    if (n < 0 || b->len + n > b->cap) { b->overflow = true; return; }
    memcpy(b->p + b->len, data, (size_t)n);
    b->len += n;
}
void ssh_put_u8(struct ssh_buf *b, uint8_t v) { ssh_put(b, &v, 1); }
void ssh_put_u32(struct ssh_buf *b, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    ssh_put(b, x, 4);
}
void ssh_put_string(struct ssh_buf *b, const void *data, int n) { ssh_put_u32(b, (uint32_t)n); ssh_put(b, data, n); }
void ssh_put_cstring(struct ssh_buf *b, const char *s) { ssh_put_string(b, s, (int)strlen(s)); }

uint32_t ssh_get_u32(struct ssh_reader *r)
{
    if (r->left < 4) { r->bad = true; r->left = 0; return 0; }
    uint32_t v = (uint32_t)r->p[0] << 24 | (uint32_t)r->p[1] << 16 | (uint32_t)r->p[2] << 8 | r->p[3];
    r->p += 4; r->left -= 4;
    return v;
}
uint8_t ssh_get_u8(struct ssh_reader *r)
{
    if (r->left < 1) { r->bad = true; return 0; }
    r->left--;
    return *r->p++;
}
const uint8_t *ssh_get_string(struct ssh_reader *r, int *len)
{
    uint32_t n = ssh_get_u32(r);
    if (r->bad || n > (uint32_t)r->left) { r->bad = true; *len = 0; return r->p; }
    const uint8_t *s = r->p;
    r->p += n; r->left -= (int)n;
    *len = (int)n;
    return s;
}
bool ssh_string_is(const uint8_t *s, int len, const char *lit)
{
    return len == (int)strlen(lit) && !memcmp(s, lit, (size_t)len);
}
/* Is 'name' one of the comma-separated entries? */
bool ssh_namelist_has(const uint8_t *list, int len, const char *name)
{
    int n = (int)strlen(name);
    for (int i = 0; i < len; ) {
        int j = i;
        while (j < len && list[j] != ',') j++;
        if (j - i == n && !memcmp(list + i, name, (size_t)n)) return true;
        i = j + 1;
    }
    return false;
}
