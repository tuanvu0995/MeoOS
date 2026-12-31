/* Checking and relocating a driver module (include/kmod.h). No hardware and no kernel state in here:
 * tests/host/kmod_test.c runs it on the development computer. */
#include "kmod.h"
#include "pkg.h"
#include "sha256.h"
#include "monocypher-ed25519.h"
#include <string.h>

static uint64_t page_up(uint64_t n) { return (n + KMOD_PAGE - 1) & ~(uint64_t)(KMOD_PAGE - 1); }

static bool signature_ok(const uint8_t *file, size_t signed_len, const struct kmod_keys *more, bool *vendor)
{
    uint8_t msg[sizeof(KMOD_SIGN_PURPOSE) + 32];
    struct sha256 s;
    memcpy(msg, KMOD_SIGN_PURPOSE, sizeof(KMOD_SIGN_PURPOSE));
    sha256_init(&s);
    sha256_update(&s, file, signed_len);
    sha256_final(&s, msg + sizeof(KMOD_SIGN_PURPOSE));
    *vendor = true;
    for (int i = 0; i < pkg_key_count; i++)
        if (pkg_keys[i].vendor && !crypto_ed25519_check(file + signed_len, pkg_keys[i].pub, msg, sizeof(msg))) return true;
    *vendor = false;
    for (int i = 0; more && i < more->n && i < KMOD_KEYS_MAX; i++)
        if (!crypto_ed25519_check(file + signed_len, more->key[i], msg, sizeof(msg))) return true;
    return false;
}

bool kmod_name_ok(const char *name)
{
    size_t n = 0;
    for (; n < KMOD_NAME_MAX && name[n]; n++)
        if (!((name[n] >= 'a' && name[n] <= 'z') || (name[n] >= '0' && name[n] <= '9') || name[n] == '_')) return false;
    return n && n < KMOD_NAME_MAX;
}

/* An entry the loader understands, with nothing in the fields that do not count */
static bool device_ok(const struct driver_device *d)
{
    if (!d->bus || d->bus >= DEVICE_BUSES || !d->fields || d->fields & ~DEVICE_FIELDS || d->zero) return false;
    if (d->bus == DEVICE_BUS_VIRTIO && d->fields != DEVICE_DEVICE_ID) return false;
    /* a device number means nothing without its vendor, a subclass nothing without its class */
    if (d->bus != DEVICE_BUS_VIRTIO && (d->fields & DEVICE_DEVICE_ID) && !(d->fields & DEVICE_VENDOR_ID)) return false;
    if (!(d->fields & (DEVICE_DEVICE_ID | DEVICE_CLASS))) return false;
    if ((d->fields & DEVICE_SUBCLASS) && !(d->fields & DEVICE_CLASS)) return false;
    if ((d->fields & DEVICE_PROTOCOL) && !(d->fields & DEVICE_SUBCLASS)) return false;
    return (d->fields & DEVICE_VENDOR_ID || !d->vendor) && (d->fields & DEVICE_DEVICE_ID || !d->device) &&
           (d->fields & DEVICE_CLASS || !d->class) && (d->fields & DEVICE_SUBCLASS || !d->subclass) &&
           (d->fields & DEVICE_PROTOCOL || !d->protocol);
}

/* n bytes at offset `at` of the image, all of it in rodata */
static bool in_rodata(const struct kmod *m, uint32_t at, size_t n, size_t align)
{
    return !(at % align) && at >= m->rodata_at && n <= m->h.rodata && at - m->rodata_at <= m->h.rodata - n;
}

const char *kmod_open(const uint8_t *file, size_t len, const uint8_t interface[32], const struct kmod_keys *more,
                      struct kmod *m)
{
    struct kmod_header *h = &m->h;
    memset(m, 0, sizeof(*m));
    if (len < sizeof(*h) + KMOD_SIG_LEN || len > KMOD_MAX_FILE) return "not a driver module";
    memcpy(h, file, sizeof(*h));
    if (memcmp(h->magic, KMOD_MAGIC, sizeof(h->magic))) return "not a driver module";
    if (!signature_ok(file, len - KMOD_SIG_LEN, more, &m->vendor))
        return more ? "not signed by the repository it comes from" : "not signed by the vendor of this system";
    if (h->format && h->format < KMOD_FORMAT) return "made for an older module format";
    if (h->format != KMOD_FORMAT || h->header_size != sizeof(*h) || h->flags || !h->version) return "unknown module format";
    if (h->arch != (uint32_t)pkg_native_arch()) return "made for another processor";
    if (memcmp(h->interface, interface, 32)) return "made for another kernel: build it again for this one";

    /* 64-bit sums of 32-bit numbers: none can wrap */
    uint64_t body = (uint64_t)h->text + h->rodata + h->data;
    uint64_t tables = (uint64_t)h->imports * sizeof(struct kmod_import) + (uint64_t)h->relocs * sizeof(struct kmod_reloc);
    if (sizeof(*h) + body + tables + KMOD_SIG_LEN != len) return "damaged module: its sizes do not add up";
    uint64_t rodata = page_up(h->text), data = rodata + page_up(h->rodata);
    uint64_t bss = (data + h->data + KMOD_BSS_ALIGN - 1) & ~(uint64_t)(KMOD_BSS_ALIGN - 1);
    uint64_t size = page_up(bss + h->bss);
    if (!h->text || size > KMOD_MAX_IMAGE) return "damaged module: no code, or too large";
    if (h->imports >= KMOD_SELF) return "damaged module: too many imports";
    if (!kmod_name_ok(h->name)) return "damaged module: bad name";

    m->text = file + sizeof(*h);
    m->rodata = m->text + h->text;
    m->data = m->rodata + h->rodata;
    m->imports = m->data + h->data;
    m->relocs = m->imports + (size_t)h->imports * sizeof(struct kmod_import);
    m->rodata_at = (uint32_t)rodata;
    m->data_at = (uint32_t)data;
    m->bss_at = (uint32_t)bss;
    m->size = (uint32_t)size;

    struct driver d;
    if (!in_rodata(m, h->driver, sizeof(d), _Alignof(struct driver))) return "damaged module: no driver";
    memcpy(&d, m->rodata + (h->driver - m->rodata_at), sizeof(d));      /* its pointers are not relocated yet */
    m->kind = d.kind;
    m->order = d.order;
    if (!d.kind || d.kind >= DRIVER_KINDS || d.order >= DRIVER_ORDERS) return "damaged module: unknown kind of driver";
    if (!h->ndevices || h->ndevices > DRIVER_DEVICES_MAX || d.ndevices != h->ndevices ||
        !in_rodata(m, h->devices, h->ndevices * sizeof(struct driver_device), _Alignof(struct driver_device)))
        return "damaged module: bad list of devices";
    m->devices = m->rodata + (h->devices - m->rodata_at);
    for (uint32_t i = 0; i < h->ndevices; i++) {
        struct driver_device e;
        memcpy(&e, m->devices + i * sizeof(e), sizeof(e));
        if (!device_ok(&e)) return "damaged module: bad list of devices";
    }
    return NULL;
}

/* n bytes at off lie within one part that the file fills */
static bool filled(const struct kmod *m, uint32_t off, uint32_t n)
{
    const uint32_t at[] = { 0, m->rodata_at, m->data_at }, len[] = { m->h.text, m->h.rodata, m->h.data };
    for (int i = 0; i < 3; i++) if (off >= at[i] && (uint64_t)off + n <= (uint64_t)at[i] + len[i]) return true;
    return false;
}

const char *kmod_load(const struct kmod *m, uint8_t *dest, uint64_t va, uint64_t (*lookup)(const char *name))
{
    memset(dest, 0, m->size);
    memcpy(dest, m->text, m->h.text);
    memcpy(dest + m->rodata_at, m->rodata, m->h.rodata);
    memcpy(dest + m->data_at, m->data, m->h.data);
    for (uint32_t i = 0; i < m->h.imports; i++) {       /* all of them, also one that no relocation uses */
        struct kmod_import im;
        memcpy(&im, m->imports + (size_t)i * sizeof(im), sizeof(im));
        if (im.name[KMOD_IMPORT_MAX - 1] || !lookup(im.name)) return "it needs a function this kernel does not offer";
    }
    for (uint32_t i = 0; i < m->h.relocs; i++) {
        struct kmod_reloc r;
        memcpy(&r, m->relocs + (size_t)i * sizeof(r), sizeof(r));
        if (!filled(m, r.offset, r.type == KMOD_ABS64 ? 8 : 4)) return "damaged module: a relocation outside it";
        uint64_t base = va;
        if (r.import != KMOD_SELF) {
            struct kmod_import im;
            if (r.import >= m->h.imports) return "damaged module: a relocation without a function";
            memcpy(&im, m->imports + (size_t)r.import * sizeof(im), sizeof(im));
            base = lookup(im.name);
        } else if (r.addend < -(int64_t)KMOD_PAGE || r.addend > (int64_t)m->size) {
            return "damaged module: a relocation to outside it";
        }
        uint64_t v = base + (uint64_t)r.addend;
        if (r.type == KMOD_PC32) v -= va + r.offset;
        if (r.type == KMOD_ABS64) {
            memcpy(dest + r.offset, &v, 8);
        } else if (r.type == KMOD_ABS32S || r.type == KMOD_PC32) {
            if ((int64_t)v != (int32_t)v) return "a function is too far away for the module";
            memcpy(dest + r.offset, &v, 4);
        } else {
            return "damaged module: unknown relocation";
        }
    }
    return NULL;
}
