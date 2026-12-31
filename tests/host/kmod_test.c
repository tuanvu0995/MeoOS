/* Host test of kernel/kmod_check.c: which driver module files are refused, and how an accepted one is put together.
 * The module is built here field by field and signed with keys of the test. */
#include <stdlib.h>
#include <string.h>
#include "kmod.h"
#include "pkg.h"
#include "sha256.h"
#include "monocypher-ed25519.h"
#include "test.h"
#include <stddef.h>

/* The keys come from fixed seeds and main() fills in their public halves, so the table that the checker knows as the
 * constant pkg_keys has a writable name here. */
#define SEED_VENDOR 7
#define SEED_THIRD  9
#ifdef __APPLE__
#define SYMBOL(name) __asm__("_" name)
#else
#define SYMBOL(name) __asm__(name)
#endif
static uint8_t secret[2][64];
struct pkg_key test_keys[2] SYMBOL("pkg_keys") = { { "vendor", true, { 0 } }, { "third party", false, { 0 } } };
const int pkg_key_count = 2;
int pkg_native_arch(void) { return PKG_ARCH_X86_64; }

enum { TEXT = 64, RODATA = 96, DATA = 16, BSS = 100, IMPORTS = 1, RELOCS = 4 };
enum { BODY = sizeof(struct kmod_header), IMPORT_AT = BODY + TEXT + RODATA + DATA,
       RELOC_AT = IMPORT_AT + IMPORTS * sizeof(struct kmod_import),
       SIGNED = RELOC_AT + RELOCS * sizeof(struct kmod_reloc), LEN = SIGNED + KMOD_SIG_LEN };
#define VA      0xffffffff80400000ull
#define FUNC    0xffffffff80001230ull

static uint8_t file[LEN], iface[32];
static struct kmod_header *const h = (void *)file;
static struct kmod_reloc rel[RELOCS];
/* The read-only data starts with the driver's description and its list of devices */
enum { DEVICES = 2, DEVICES_AT = sizeof(struct driver) };
static struct driver_device list[DEVICES];
static struct driver described;

static void sign(int key)
{
    uint8_t msg[sizeof(KMOD_SIGN_PURPOSE) + 32];
    struct sha256 s;
    memcpy(msg, KMOD_SIGN_PURPOSE, sizeof(KMOD_SIGN_PURPOSE));
    sha256_init(&s);
    sha256_update(&s, file, SIGNED);
    sha256_final(&s, msg + sizeof(KMOD_SIGN_PURPOSE));
    crypto_ed25519_sign(file + SIGNED, secret[key], msg, sizeof(msg));
}

static void make(void)
{
    struct kmod_import im = { "kprintf" };
    memset(file, 0, sizeof(file));
    memcpy(h->magic, KMOD_MAGIC, sizeof(h->magic));
    h->format = KMOD_FORMAT;
    h->header_size = sizeof(*h);
    h->arch = PKG_ARCH_X86_64;
    h->version = 1;
    h->text = TEXT; h->rodata = RODATA; h->data = DATA; h->bss = BSS;
    h->driver = KMOD_PAGE;
    h->devices = KMOD_PAGE + DEVICES_AT; h->ndevices = DEVICES;
    h->imports = IMPORTS; h->relocs = RELOCS;
    memcpy(h->interface, iface, 32);
    strcpy(h->name, "sample");
    memset(file + BODY, 0x11, TEXT);
    memset(file + BODY + TEXT, 0x22, RODATA);
    memset(&described, 0, sizeof(described));
    described.kind = DRIVER_NET;
    described.order = 20;
    described.ndevices = DEVICES;
    list[0] = (struct driver_device)DEVICE_PCI(0x8086, 0x10d3);
    list[1] = (struct driver_device)DEVICE_USB_CLASS(3, 1, 2);
    memset(file + BODY + TEXT + RODATA, 0x33, DATA);
    memcpy(file + IMPORT_AT, &im, sizeof(im));
    rel[0] = (struct kmod_reloc){ 4, KMOD_PC32, 0, -4 };                                /* a call of kprintf */
    rel[1] = (struct kmod_reloc){ 16, KMOD_ABS32S, KMOD_SELF, 2 * KMOD_PAGE };          /* the address of its data */
    rel[2] = (struct kmod_reloc){ KMOD_PAGE + offsetof(struct driver, start), KMOD_ABS64, KMOD_SELF, 32 };   /* a pointer to its code */
    rel[3] = (struct kmod_reloc){ 2 * KMOD_PAGE + 8, KMOD_ABS64, 0, 0 };                /* a pointer to kprintf */
}

static void finish(void)
{
    memcpy(file + RELOC_AT, rel, sizeof(rel));
    memcpy(file + BODY + TEXT, &described, sizeof(described));
    memcpy(file + BODY + TEXT + DEVICES_AT, list, sizeof(list));
    sign(0);
}

static uint64_t lookup(const char *name) { return strcmp(name, "kprintf") ? 0 : FUNC; }

static const struct kmod_keys *more;            /* the signers of an added repository */

/* Exactly LEN bytes on the heap, so that the address sanitizer sees a read past the end */
static const char *open_copy(size_t len, struct kmod *m)
{
    uint8_t *c = malloc(len);
    memcpy(c, file, len);
    const char *why = kmod_open(c, len, iface, more, m);
    free(c);
    return why;
}

static bool refused(const char *part)
{
    struct kmod m;
    const char *why = open_copy(LEN, &m);
    return why && strstr(why, part);
}

static const char *load(uint8_t **image, uint64_t va, uint64_t (*find)(const char *))
{
    struct kmod m;
    const char *why = kmod_open(file, LEN, iface, more, &m);
    if (why) return why;
    *image = malloc(m.size);
    memset(*image, 0xee, m.size);
    return kmod_load(&m, *image, va, find);
}

static bool load_refused(void)
{
    uint8_t *image = NULL;
    finish();
    const char *why = load(&image, VA, lookup);
    free(image);
    make();
    return why != NULL;
}

static uint64_t none(const char *name) { return 0; }

int main(void)
{
    struct kmod m;
    for (int i = 0; i < 2; i++) {
        uint8_t seed[32];
        memset(seed, i ? SEED_THIRD : SEED_VENDOR, sizeof(seed));
        crypto_ed25519_key_pair(secret[i], test_keys[i].pub, seed);
    }
    memset(iface, 0x5a, sizeof(iface));

    SECTION("a good module");
    make(); finish();
    CHECK(!open_copy(LEN, &m));
    CHECK(m.rodata_at == KMOD_PAGE && m.data_at == 2 * KMOD_PAGE && m.bss_at == 2 * KMOD_PAGE + 64 && m.size == 3 * KMOD_PAGE);
    CHECK(m.kind == DRIVER_NET && m.order == 20 && m.devices);
    uint8_t *image = NULL;
    CHECK(!load(&image, VA, lookup));
    if (image) {
        int32_t v32; uint64_t v64;
        memcpy(&v32, image + 4, 4);
        CHECK(VA + 4 + 4 + (int64_t)v32 == FUNC);
        memcpy(&v32, image + 16, 4);
        CHECK((uint64_t)(int64_t)v32 == VA + 2 * KMOD_PAGE);
        memcpy(&v64, image + KMOD_PAGE + offsetof(struct driver, start), 8);
        CHECK(v64 == VA + 32);
        memcpy(&v64, image + 2 * KMOD_PAGE + 8, 8);
        CHECK(v64 == FUNC);
        CHECK(image[0] == 0x11 && image[KMOD_PAGE + RODATA - 1] == 0x22 && image[2 * KMOD_PAGE] == 0x33);
        bool clear = true;
        for (int i = 0; i < BSS; i++) clear &= !image[2 * KMOD_PAGE + 64 + i];
        CHECK(clear);
    }
    free(image);

    SECTION("any changed byte, any other length");
    int passed = 0;
    for (size_t i = 0; i < LEN; i++) {
        file[i] ^= 1;
        passed += !open_copy(LEN, &m);
        file[i] ^= 1;
    }
    CHECK(passed == 0);
    for (size_t n = 0; n < LEN; n++) passed += !open_copy(n, &m);
    CHECK(passed == 0);

    SECTION("signature");
    sign(1);
    CHECK(refused("signed by the vendor"));
    struct kmod_keys repository = { .n = 1 };           /* of an added repository */
    more = &repository;
    CHECK(refused("signed by the repository"));         /* another key than its signer */
    repository.n = 2;
    memcpy(repository.key[1], test_keys[1].pub, 32);
    CHECK(!open_copy(LEN, &m) && !m.vendor);
    file[BODY] ^= 1;
    CHECK(refused("signed by the repository"));
    file[BODY] ^= 1;
    repository.n = 1;                                   /* the key is there, but not counted any more */
    CHECK(refused("signed by the repository"));
    sign(0);
    CHECK(!open_copy(LEN, &m) && m.vendor);             /* the vendor's stays the vendor's */
    more = NULL;

    SECTION("header fields, all correctly signed");
#define FIELD(change, part) do { make(); change; finish(); CHECK(refused(part)); } while (0)
    FIELD(h->format++, "format");
    FIELD(h->header_size++, "format");
    FIELD(h->flags = 1, "format");
    FIELD(h->version = 0, "format");
    FIELD(h->arch = PKG_ARCH_AARCH64, "processor");
    FIELD(h->interface[31] ^= 1, "kernel");
    FIELD(h->text++, "sizes");
    FIELD(h->relocs--, "sizes");
    FIELD(h->imports = 0xffffffff, "sizes");
    FIELD((h->text = 0, h->rodata += TEXT), "no code");
    FIELD(h->bss = KMOD_MAX_IMAGE, "too large");
    FIELD(h->bss = 0xffffffff, "too large");
    FIELD(h->name[0] = 0, "name");
    FIELD(memset(h->name, 'a', sizeof(h->name)), "name");
    FIELD(strcpy(h->name, "../x"), "name");
    FIELD(strcpy(h->name, "Sample"), "name");
    FIELD(h->format = 1, "older module format");
    FIELD(h->format = 0, "unknown");

    SECTION("the driver and its list of devices, all correctly signed");
    FIELD(h->driver = 0, "no driver");                              /* in the code */
    FIELD(h->driver = 2 * KMOD_PAGE, "no driver");                  /* in the data */
    FIELD(h->driver += 4, "no driver");
    FIELD(h->driver = 0xfffffff8, "no driver");
    FIELD(h->driver = KMOD_PAGE + RODATA - 8, "no driver");         /* over the end */
    FIELD(described.kind = 0, "kind");
    FIELD(described.kind = DRIVER_KINDS, "kind");
    FIELD(described.order = DRIVER_ORDERS, "kind");
    FIELD((h->ndevices = 0, described.ndevices = 0), "list");
    FIELD(h->ndevices = 1, "list");                                 /* the two lengths differ */
    FIELD((h->ndevices = 6, described.ndevices = 6), "list");       /* over the end of the read-only data */
    FIELD((h->ndevices = DRIVER_DEVICES_MAX + 1, described.ndevices = DRIVER_DEVICES_MAX + 1), "list");
    FIELD((h->ndevices = 0xffffffff, described.ndevices = 0xffffffff), "list");
    FIELD(h->devices = 0, "list");
    FIELD(h->devices = 2 * KMOD_PAGE, "list");
    FIELD(h->devices = 0xfffffffe, "list");
    FIELD(h->devices++, "list");
    FIELD(list[1].bus = 0, "list");
    FIELD(list[1].bus = DEVICE_BUSES, "list");
    FIELD(list[1].fields = 0, "list");
    FIELD(list[1].fields |= 32, "list");
    FIELD(list[1].zero = 1, "list");
    FIELD(list[1].vendor = 1, "list");                              /* a value in a field that does not count */
    FIELD(list[0].class = 3, "list");
    FIELD(list[0].fields = DEVICE_VENDOR_ID, "list");               /* every device of a vendor */
    FIELD((list[0].fields = DEVICE_DEVICE_ID, list[0].vendor = 0), "list");
    FIELD((list[1].fields &= ~DEVICE_CLASS, list[1].class = 0), "list");
    FIELD((list[1].fields &= ~DEVICE_SUBCLASS, list[1].subclass = 0), "list");
    FIELD((list[0] = (struct driver_device)DEVICE_VIRTIO(1), list[0].fields |= DEVICE_VENDOR_ID), "list");
    make(); list[0] = (struct driver_device)DEVICE_VIRTIO(1); finish();
    CHECK(!open_copy(LEN, &m));

    SECTION("relocations, all correctly signed");
    make();
    rel[0].offset = TEXT - 3;           CHECK(load_refused());      /* over the end of the code */
    rel[0].offset = 0xffffffff;         CHECK(load_refused());
    rel[2].offset = KMOD_PAGE - 4;      CHECK(load_refused());      /* between two parts */
    rel[3].offset = 2 * KMOD_PAGE + 64; CHECK(load_refused());      /* in the bss */
    rel[0].type = 0;                    CHECK(load_refused());
    rel[0].type = 4;                    CHECK(load_refused());
    rel[0].import = 1;                  CHECK(load_refused());      /* there is only number 0 */
    rel[1].addend = 1 << 30;            CHECK(load_refused());
    rel[1].addend = INT64_MIN;          CHECK(load_refused());
    rel[0].addend = INT64_MAX;          CHECK(load_refused());

    SECTION("functions");
    finish();
    CHECK(load(&image, VA, none) != NULL);
    free(image);
    CHECK(load(&image, 0x100000000ull, lookup) != NULL);            /* the kernel is out of reach from there */
    free(image);
    make();
    memset(file + IMPORT_AT, 'k', sizeof(struct kmod_import));      /* a name without an end */
    CHECK(load_refused());
    return test_end("kmod");
}
