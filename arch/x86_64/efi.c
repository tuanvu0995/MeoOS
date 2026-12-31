/* UEFI entry: c3os.bin is its own boot loader. The firmware loads the file as an EFI application and calls
 * efi_entry (start.S), which calls efi_main() here. On an installed disk it is the loader: it chooses a system slot
 * as every MeoOS loader does (lib/abboot.c), verifies it and calls that image's efi_entry; on a disk without
 * system slots, or when none can be started, it goes on itself. It collects what the kernel needs into
 * a struct boot_info (bootinfo.h), copies the image to a 2 MB aligned address, leaves boot services and jumps to
 * start64, the entry every loader uses.
 *
 * Like early.c this runs where the firmware put the image, not at the link address: the file is compiled
 * position independent, has no initialised variable it writes (the copy is taken while this code runs) and calls
 * only files built the same way (EARLY_OBJS, arch.mk). The few variables of the loader are in .bss, which the
 * firmware provides to the image it loaded; an image started from a slot has none and does not use them. Only the definitions that are used are declared; names follow the UEFI
 * specification. */
#pragma GCC visibility push(hidden)
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "layout.h"
#include "bootinfo.h"
#include "efi.h"
#include "slotload.h"
#include "gopmode.h"
#include "bootpath.h"
#include "abboot.h"

static const struct efi_guid
    GUID_LOADED_IMAGE = { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } },
    GUID_DEVICE_PATH  = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } },
    GUID_BLOCK_IO     = { 0x964e5b21, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } },
    GUID_GOP          = { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } },
    GUID_EDID_ACTIVE  = { 0xbd8c1056, 0x9f36, 0x44ec, { 0x92, 0xa8, 0xa6, 0x33, 0x7f, 0x81, 0x79, 0x86 } },
    GUID_EDID_FOUND   = { 0x1c0c34f6, 0xd380, 0x41fa, { 0xa0, 0x49, 0x8a, 0xd0, 0x6c, 0x1a, 0x66, 0xaa } },
    GUID_PCI_IO       = { 0x4cf5b200, 0x68b8, 0x4ca5, { 0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a } },
    GUID_ACPI_20      = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } },
    GUID_ACPI_10      = { 0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } },
    /* a configuration table of our own: struct ab_handoff, from the loader to the image it starts */
    GUID_AB_HANDOFF   = { 0x6d656f6f, 0x7368, 0x4f66, { 0x9b, 0x2a, 0x41, 0x42, 0x68, 0x61, 0x6e, 0x64 } };

struct efi_loaded_image {
    uint32_t revision; efi_handle parent; struct efi_system_table *system; efi_handle device;
    void *file_path, *reserved; uint32_t options_size; void *options; void *image_base;
};

struct efi_gop_info { uint32_t version, width, height, format, mask_r, mask_g, mask_b, mask_x, pixels_per_line; };
struct efi_gop_mode { uint32_t max_mode, mode; struct efi_gop_info *info; uint64_t info_size, fb_base, fb_size; };
struct efi_gop {
    efi_status (EFIAPI *query_mode)(struct efi_gop *, uint32_t mode, uint64_t *size, struct efi_gop_info **info);
    efi_status (EFIAPI *set_mode)(struct efi_gop *, uint32_t mode);
    void *blt;
    struct efi_gop_mode *mode;
};
struct efi_edid { uint32_t size; uint8_t *data; };

struct efi_pci_io {
    void *access[14];           /* poll, memory, I/O, configuration, copy, map, buffers, flush */
    efi_status (EFIAPI *get_location)(struct efi_pci_io *, uint64_t *seg, uint64_t *bus, uint64_t *dev, uint64_t *fn);
};

struct efi_block_media { uint32_t media_id; bool removable, present, logical_partition, read_only, write_caching;
                         uint32_t block_size, io_align; uint64_t last_block; };
struct efi_block_io {
    uint64_t revision;
    struct efi_block_media *media;
    void *reset;
    efi_status (EFIAPI *read_blocks)(struct efi_block_io *, uint32_t media_id, uint64_t lba, uint64_t size, void *buf);
    efi_status (EFIAPI *write_blocks)(struct efi_block_io *, uint32_t media_id, uint64_t lba, uint64_t size,
                                      const void *buf);
    efi_status (EFIAPI *flush_blocks)(struct efi_block_io *);
};

/* Device path nodes: type, subtype, length (2 bytes, unaligned). The node of a GPT partition is type 4
 * (media), subtype 1 (hard drive): partition number (4), start (8), size (8), signature (16), MBR type (1),
 * signature type (1; 2 = GUID). */
#define DP_LEN(n)   ((unsigned)(n)[2] | ((unsigned)(n)[3] << 8))
#define DP_END(n)   ((n)[0] == 0x7f)
#define DEVICE_PATH_MAX 1024            /* a path the firmware made: its end node is well inside this */

extern uint8_t _start[], _load_end[], _end[], start64[];

static void copy(void *d, const void *s, uint64_t n)
{
    uint8_t *dp = d; const uint8_t *sp = s;
    while (n--) *dp++ = *sp++;
}
static void zero(void *d, uint64_t n) { for (uint8_t *p = d; n--; ) *p++ = 0; }

static void say(struct efi_system_table *st, const uint16_t *text)
{
    if (st->con_out) st->con_out->output_string(st->con_out, text);
}

/* The stage cannot go on: say why and give time to read it. Returning hands the machine to the firmware, which
 * then tries its next boot entry without a word; a key, or FAIL_WAIT_S without one, lets it. */
#define FAIL_WAIT_S 30
static efi_status fail(struct efi_system_table *st, const uint16_t *why, efi_status status)
{
    say(st, why);
    say(st, u"MeoOS: press a key to return to the firmware (or wait 30 seconds)\r\n");
    struct efi_key key;
    if (st->con_in) st->con_in->reset(st->con_in, false);      /* a key still held from the boot menu */
    for (unsigned tenths = 0; tenths < FAIL_WAIT_S * 10; tenths++) {
        if (st->con_in && !EFI_ERROR(st->con_in->read_key_stroke(st->con_in, &key))) break;
        st->boot->stall(100000);
    }
    return status;
}

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static char *put_text(char *p, const char *s) { while (*s) *p++ = *s++; return p; }

static char *put_number(char *p, uint64_t v)
{
    char d[20];
    int n = 0;
    do d[n++] = (char)('0' + v % 10); while (v /= 10);
    while (n) *p++ = d[--n];
    return p;
}

static void *pages_below_4g(struct efi_boot_services *bs, uint64_t bytes)
{
    uint64_t addr = 0xffffffffull;
    if (EFI_ERROR(bs->allocate_pages(ALLOCATE_MAX_ADDRESS, EFI_LOADER_DATA, (bytes + 0xfff) >> 12, &addr))) return NULL;
    return (void *)addr;
}

static unsigned shift_of(uint32_t mask)             /* bit position of an 8-bit channel, 255 if it is not one */
{
    for (unsigned s = 0; s <= 24; s++) if (mask == (0xffu << s)) return s;
    return 255;
}

/* A graphics output as a struct boot_fb. False: it has no linear framebuffer the kernel can draw into. */
static bool fill_fb(const struct efi_gop *gop, struct boot_fb *fb)
{
    if (!gop || !gop->mode || !gop->mode->info || !gop->mode->fb_base) return false;
    const struct efi_gop_info *in = gop->mode->info;
    if (in->format == 0)      { fb->red_shift = 0;  fb->green_shift = 8; fb->blue_shift = 16; }     /* RGBX */
    else if (in->format == 1) { fb->red_shift = 16; fb->green_shift = 8; fb->blue_shift = 0; }      /* BGRX */
    else if (in->format == 2) {
        fb->red_shift = (uint8_t)shift_of(in->mask_r);
        fb->green_shift = (uint8_t)shift_of(in->mask_g);
        fb->blue_shift = (uint8_t)shift_of(in->mask_b);
        if (fb->red_shift == 255 || fb->green_shift == 255 || fb->blue_shift == 255) return false;
    } else return false;                            /* PixelBltOnly */
    fb->addr = gop->mode->fb_base;
    fb->width = in->width;
    fb->height = in->height;
    fb->pitch = in->pixels_per_line * 4;
    fb->bpp = 32;
    return true;
}

/* A line of the loader's log: text, then "WxH" */
static void log_size(struct efi_log *log, const char *text, struct gop_size size, const char *more)
{
    char t[96];
    char *p = put_text(t, text);
    p = put_number(p, size.width);
    p = put_text(p, "x");
    p = put_number(p, size.height);
    p = put_text(p, more);
    *p = 0;
    efi_log_line(log, t, NULL, 0);
}

/* What the monitor on this output prefers, 0 x 0 if the firmware does not say */
static struct gop_size monitor_size(struct efi_boot_services *bs, efi_handle output)
{
    struct gop_size size = { 0, 0 };
    for (unsigned i = 0; i < 2; i++) {                  /* no table of addresses: this code is not relocated */
        const struct efi_guid *from = i ? &GUID_EDID_FOUND : &GUID_EDID_ACTIVE;
        struct efi_edid *e = NULL;
        if (!EFI_ERROR(bs->handle_protocol(output, from, (void **)&e)) && e && gop_edid_size(e->data, e->size, &size))
            break;
    }
    return size;
}

/* Set the monitor's own resolution on this output, or the best listed one (gopmode.h). The firmware may hand
 * over a small mode, for example after its settings were reset. Every failure leaves or restores its mode. */
#define GOP_MODES 128
static void choose_mode(struct efi_boot_services *bs, efi_handle output, struct efi_log *log)
{
    struct efi_gop *g;
    if (EFI_ERROR(bs->handle_protocol(output, &GUID_GOP, (void **)&g)) || !g || !g->mode) return;
    struct gop_size modes[GOP_MODES], edid = monitor_size(bs, output);
    uint32_t n = g->mode->max_mode < GOP_MODES ? g->mode->max_mode : GOP_MODES, current = g->mode->mode;
    log_size(log, "screen: the monitor prefers ", edid, edid.width ? "" : " (not known)");
    for (uint32_t i = 0; i < n; i++) {
        struct efi_gop_info *in = NULL;
        uint64_t size = 0;
        modes[i].width = modes[i].height = 0;
        if (EFI_ERROR(g->query_mode(g, i, &size, &in)) || !in) continue;
        if (size >= sizeof(*in))
            modes[i] = gop_usable(in->format, in->mask_r, in->mask_g, in->mask_b, in->pixels_per_line, in->width, in->height);
        struct gop_size listed = { in->width, in->height };
        log_size(log, "screen: listed ", listed, i == current ? (modes[i].width ? ", current" : ", current, unusable")
                                                                : (modes[i].width ? "" : ", unusable"));
        bs->free_pool(in);
    }
    int best = gop_choose(modes, n, edid, current);
    if (best < 0) {
        efi_log_line(log, "screen: the firmware's mode stays", NULL, 0);
        return;
    }
    struct boot_fb fb;
    if (!EFI_ERROR(g->set_mode(g, (uint32_t)best)) && fill_fb(g, &fb)) {
        log_size(log, "screen: set to ", modes[best], "");
        return;
    }
    log_size(log, "screen: could not set ", modes[best], ", back to the firmware's mode");
    g->set_mode(g, current);
}

/* The firmware's framebuffers. Several handles may carry the graphics protocol: one per output of a real
 * adapter (with a device path) and the firmware's console multiplexer (without). The kernel takes the one the
 * firmware's console draws on, which is the one somebody can see; if that cannot be told, the first below a
 * PCI device. The other real outputs are kept as mirrors for the boot log. */
static void find_framebuffer(struct efi_boot_services *bs, struct efi_system_table *st, struct boot_info *bi,
                             struct efi_log *log)
{
    uint64_t n = 0, console = 0;
    efi_handle *handles = NULL, dev;
    struct efi_gop *g;
    struct efi_pci_io *p, *owner = NULL;
    void *path;
    struct boot_fb fb, found[BOOT_MIRRORS + 1];
    struct efi_pci_io *pci[BOOT_MIRRORS + 1];
    efi_handle output[BOOT_MIRRORS + 1];
    unsigned count = 0, best = 0, blt_only = 0;

    if (st->con_out_handle && !EFI_ERROR(bs->handle_protocol(st->con_out_handle, &GUID_GOP, (void **)&g)) && g &&
        g->mode) console = g->mode->fb_base;
    if (!EFI_ERROR(bs->locate_handle_buffer(BY_PROTOCOL, &GUID_GOP, NULL, &n, &handles)) && handles) {
        for (uint64_t i = 0; i < n && count <= BOOT_MIRRORS; i++) {
            if (EFI_ERROR(bs->handle_protocol(handles[i], &GUID_DEVICE_PATH, &path)) || !path) continue;
            if (EFI_ERROR(bs->handle_protocol(handles[i], &GUID_GOP, (void **)&g)) || !g) continue;
            zero(&fb, sizeof(fb));
            if (!fill_fb(g, &fb)) { blt_only++; continue; }
            bool twice = false;
            for (unsigned k = 0; k < count; k++) if (found[k].addr == fb.addr) twice = true;
            if (twice) continue;
            owner = NULL;
            if (!EFI_ERROR(bs->locate_device_path(&GUID_PCI_IO, &path, &dev)) &&
                !EFI_ERROR(bs->handle_protocol(dev, &GUID_PCI_IO, (void **)&p))) owner = p;
            copy(&found[count], &fb, sizeof(fb));
            output[count] = handles[i];
            pci[count++] = owner;
        }
        bs->free_pool(handles);
    }
    if (!count) {                                   /* no real output answered: whatever there is */
        zero(&fb, sizeof(fb));
        if (!EFI_ERROR(bs->locate_protocol(&GUID_GOP, NULL, (void **)&g)) && fill_fb(g, &fb)) {
            copy(&found[0], &fb, sizeof(fb));
            pci[0] = NULL;
            output[0] = NULL;                       /* no handle to ask: its mode stays */
            count = 1;
        }
    }
    if (!count) {
        say(st, blt_only ? u"MeoOS: the graphics output has no linear framebuffer: the screen stays dark after this\r\n"
                         : u"MeoOS: no graphics output found: nothing will be shown after this\r\n");
        return;
    }
    for (unsigned k = count; k-- > 0; ) if (pci[k]) best = k;
    for (unsigned k = 0; k < count; k++) if (console && found[k].addr == console) best = k;

    if (output[best]) {                             /* only the screen the kernel draws on */
        choose_mode(bs, output[best], log);
        if (!EFI_ERROR(bs->handle_protocol(output[best], &GUID_GOP, (void **)&g)) && g) {
            zero(&fb, sizeof(fb));
            if (fill_fb(g, &fb)) copy(&found[best], &fb, sizeof(fb));
        }
    }

    copy(&bi->fb, &found[best], sizeof(fb));
    bi->have_fb = true;
    for (unsigned k = 0; k < count && bi->nmirror < BOOT_MIRRORS; k++)
        if (k != best) copy(&bi->mirror[bi->nmirror++], &found[k], sizeof(fb));
    uint64_t seg, bus, d, fn;
    if (pci[best] && !EFI_ERROR(pci[best]->get_location(pci[best], &seg, &bus, &d, &fn)) && seg == 0 && bus < 256) {
        bi->fb.owner_valid = true;
        bi->fb.owner_bus = (uint8_t)bus;
        bi->fb.owner_devfn = (uint8_t)(d << 3 | fn);
    }
}

/* A white square in the top left corner, the n-th from the left: how far the boot got before there is a
 * console. Drawn through the firmware's page tables, which map the framebuffer where it is. */
static void mark(const struct boot_info *bi, unsigned n)
{
    if (!bi->have_fb || bi->fb.width < (n + 1) * 24 || bi->fb.height < 24) return;
    for (unsigned y = 4; y < 20; y++) {
        uint32_t *line = (uint32_t *)(bi->fb.addr + (uint64_t)y * bi->fb.pitch);
        for (unsigned x = 4; x < 20; x++) line[n * 24 + x] = 0xffffffffu;
    }
}

/* The firmware's handle of the whole disk the image's partition is on, and that partition's GUID into
 * esp_guid (NULL: not asked for). NULL: not started from a partition of a GPT disk. */
static struct efi_block_io *boot_block_io(struct efi_boot_services *bs, efi_handle image, uint8_t *esp_guid)
{
    struct efi_loaded_image *li;
    uint8_t *path, whole[256];
    if (EFI_ERROR(bs->handle_protocol(image, &GUID_LOADED_IMAGE, (void **)&li)) || !li->device) return NULL;
    if (EFI_ERROR(bs->handle_protocol(li->device, &GUID_DEVICE_PATH, (void **)&path)) || !path) return NULL;
    unsigned off = 0;
    for (const uint8_t *n = path; ; n += DP_LEN(n), off = (unsigned)(n - path)) {
        if (DP_END(n) || DP_LEN(n) < 4) return NULL;                        /* not booted from a partition */
        if (n[0] == 4 && n[1] == 1 && DP_LEN(n) >= 42 && n[41] == 2) {
            if (esp_guid) copy(esp_guid, n + 24, 16);
            break;
        }
    }
    if (off + 4 > sizeof(whole)) return NULL;
    copy(whole, path, off);                                                 /* the path up to the disk itself */
    whole[off] = 0x7f; whole[off + 1] = 0xff; whole[off + 2] = 4; whole[off + 3] = 0;
    void *wp = whole;
    efi_handle disk;
    struct efi_block_io *bio;
    if (EFI_ERROR(bs->locate_device_path(&GUID_BLOCK_IO, &wp, &disk)) || !DP_END((uint8_t *)wp)) return NULL;
    if (EFI_ERROR(bs->handle_protocol(disk, &GUID_BLOCK_IO, (void **)&bio)) || !bio->media) return NULL;
    uint32_t bsz = bio->media->block_size;
    return bsz < 512 || bsz > 4096 || bio->media->logical_partition ? NULL : bio;
}

/* Which disk did the image come from? The partition's GUID is in the device path of the image's device;
 * the disk's GUID is read from the GPT header of the disk above it. */
static void find_boot_disk(struct efi_boot_services *bs, efi_handle image, struct boot_info *bi)
{
    uint8_t sector[4096];
    struct efi_block_io *bio = boot_block_io(bs, image, bi->esp_guid);
    struct efi_loaded_image *li;
    const uint8_t *path;
    if (!bio || EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, 1, bio->media->block_size, sector))) return;
    static const char sig[] = "EFI PART";
    for (unsigned i = 0; i < 8; i++) if (sector[i] != (uint8_t)sig[i]) return;
    copy(bi->disk_guid, sector + 56, 16);
    bi->have_boot_disk = true;
    /* the path of the image's partition says how the firmware reached the disk */
    if (!EFI_ERROR(bs->handle_protocol(image, &GUID_LOADED_IMAGE, (void **)&li)) && li->device &&
        !EFI_ERROR(bs->handle_protocol(li->device, &GUID_DEVICE_PATH, (void **)&path)) && path)
        bi->boot_bus = boot_path_bus(path, DEVICE_PATH_MAX);
}

static bool slot_read(void *ctx, uint64_t lba, void *buf, uint32_t len)
{
    struct efi_block_io *bio = ctx;
    return !EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, lba, len, buf));
}

/* ---- the loader of an installed disk ---- */
/* The disk behind struct ab_io, whose functions take no context. Everything goes through one aligned buffer: the
 * firmware may demand an alignment of the memory it moves (media->io_align). */
static struct efi_block_io *disk;       /* .bss */
static uint8_t *bounce;                 /* SLOT_CHUNK bytes, page aligned */
#define SLOT_CHUNK (64u << 10)

static int disk_read(uint64_t addr, void *buf, uint32_t len)
{
    uint32_t bs = disk->media->block_size;
    for (uint8_t *to = buf; len; ) {
        uint32_t skip = (uint32_t)(addr % bs);
        uint32_t n = len < SLOT_CHUNK - skip ? len : SLOT_CHUNK - skip;
        uint32_t span = (skip + n + bs - 1) / bs * bs;
        if (EFI_ERROR(disk->read_blocks(disk, disk->media->media_id, addr / bs, span, bounce))) return -1;
        copy(to, bounce + skip, n);
        to += n;
        addr += n;
        len -= n;
    }
    return 0;
}

static int disk_write(uint64_t addr, const void *buf, uint32_t len)     /* whole blocks */
{
    uint32_t bs = disk->media->block_size;
#ifndef DISK_INTERNAL_ROOT
    return -1;                          /* a build that cannot write an internal disk: its loader does not either */
#endif
    if (addr % bs || len % bs || len > SLOT_CHUNK) return -1;
    copy(bounce, buf, len);
    return EFI_ERROR(disk->write_blocks(disk, disk->media->media_id, addr / bs, len, bounce)) ? -1 : 0;
}

static int disk_flush(void) { return EFI_ERROR(disk->flush_blocks(disk)) ? -1 : 0; }

struct stage {
    struct efi_boot_services *bs;
    struct ab_io io;
    struct ab_super sb;                 /* only the slots: built from the partition table */
    uint8_t *scratch;                   /* SLOT_CHUNK bytes */
    uint64_t at;                        /* where the loaded payload is */
    const char *why;                    /* the last thing worth a line in BOOT.LOG */
};

/* A line for BOOT.LOG about a slot; the first one stays: it is about the slot the state chose */
static void slot_said(struct stage *s, int slot, const char *a, const char *b)
{
    if (!s->why) s->why = slot == AB_SLOT_A ? a : b;
}

static enum ab_load load_slot(void *ctx, int slot, struct ab_image *h)
{
    struct stage *s = ctx;
    int err = s->io.read(s->sb.slot_off[slot], h, sizeof(*h)) ? AB_E_IO : ab_image_check_header(h, s->sb.slot_size);
    if (err) {
        slot_said(s, slot, "slot A holds no system image this loader takes", "slot B holds no system image this loader takes");
        return err == AB_E_IO ? AB_LOAD_UNAVAILABLE : AB_LOAD_REJECTED;
    }
    uint64_t at = 0xffffffffull, pages = ((uint64_t)h->payload_size + 0xfff) >> 12;
    /* code: some firmware maps data as not executable */
    if (EFI_ERROR(s->bs->allocate_pages(ALLOCATE_MAX_ADDRESS, EFI_LOADER_CODE, pages, &at))) {
        slot_said(s, slot, "no memory for the image of slot A", "no memory for the image of slot B");
        return AB_LOAD_UNAVAILABLE;
    }
    err = ab_slot_verify(&s->io, &s->sb, slot, h, s->scratch, SLOT_CHUNK, (void *)at);
    if (err) {
        slot_said(s, slot, "slot A does not have its hash", "slot B does not have its hash");
        return err == AB_E_HASH ? AB_LOAD_REJECTED : AB_LOAD_UNAVAILABLE;
    }
    s->at = at;
    return AB_LOAD_OK;
}

static bool check_slot(void *ctx, int slot, struct ab_image *h)
{
    struct stage *s = ctx;
    return !ab_slot_verify(&s->io, &s->sb, slot, h, s->scratch, SLOT_CHUNK, NULL);
}

static void erase_slot(void *ctx, int slot)
{
    struct stage *s = ctx;
    zero(s->scratch, AB_BLOCK);
    if (s->io.write(s->sb.slot_off[slot], s->scratch, AB_BLOCK) || s->io.sync())
        s->why = "the failed slot's header could not be erased";
}

static void boot_event(void *ctx, enum ab_boot_event e, int slot, const struct ab_state *st)
{
    struct stage *s = ctx;
    if (e == AB_BOOT_SAVE_FAILED) s->why = "the boot state could not be saved";
}

typedef efi_status (EFIAPI *efi_entry_fn)(efi_handle image, struct efi_system_table *st);
typedef efi_status (EFIAPI *install_table_fn)(const struct efi_guid *guid, void *table);

/* Start the system of the boot disk's slots. Returns only when this stage has to go on itself: *why says why,
 * NULL when the disk has no slots. An image started this way runs as this application: the firmware knows of
 * nothing but the loader. */
static efi_status start_slot(efi_handle image, struct efi_system_table *st, const char **why, bool *started)
{
    struct efi_boot_services *bs = st->boot;
    *why = NULL;
    *started = false;
    disk = boot_block_io(bs, image, NULL);
    if (!disk) return 0;
    bounce = pages_below_4g(bs, SLOT_CHUNK);
    struct stage s;
    zero(&s, sizeof(s));
    s.bs = bs;
    s.scratch = pages_below_4g(bs, SLOT_CHUNK);
    struct ab_handoff *ho = pages_below_4g(bs, sizeof(*ho));
    if (!bounce || !s.scratch || !ho) return 0;

    struct slot_disk d;
    d.read = slot_read;
    d.ctx = disk;
    d.block_size = disk->media->block_size;
    d.blocks = disk->media->last_block + 1;
    struct slot_layout l;
    enum slot_result r = slot_find(&d, &l, bounce);
    if (r != SLOT_OK) {
        if (r == SLOT_UNREADABLE) *why = "the partition table cannot be read";
        return 0;
    }
    s.io.read = disk_read;
    s.io.write = disk_write;
    s.io.sync = disk_flush;
    s.io.state_base = l.state_off;
    s.sb.slot_off[0] = l.slot_off[0];
    s.sb.slot_off[1] = l.slot_off[1];
    s.sb.slot_size = l.slot_size;

    struct ab_boot_ops ops;
    ops.load = load_slot;
    ops.check = check_slot;
    ops.erase = erase_slot;
    ops.event = boot_event;
    ops.ctx = &s;
    struct ab_boot boot;
    int err = ab_boot_select(&s.io, &ops, &boot);
    uint32_t entry = err ? 0 : slot_entry((const uint8_t *)s.at, boot.image.payload_size);
    if (!entry) {
        *why = s.why ? s.why : "no system slot can be started";
        return 0;
    }

    zero(ho, sizeof(*ho));
    ho->magic = AB_HANDOFF_MAGIC;
    ho->slot = boot.slot;
    ho->trial = boot.trial;
    ho->result = boot.unsaved ? AB_RES_STATE_UNSAVED : boot.result;        /* the kernel's log reports it */
    ho->failed_slot = boot.failed;
    ho->version = boot.image.version;
    copy(ho->name, boot.image.name, sizeof(ho->name));
    ho->crc = ab_crc32(ho, offsetof(struct ab_handoff, crc));
    if (EFI_ERROR(((install_table_fn)bs->install_config_table)(&GUID_AB_HANDOFF, ho))) {
        *why = "the loader cannot hand over to the system slot";
        return 0;
    }
    *started = true;
    return ((efi_entry_fn)(s.at + entry))(image, st);
}

static bool same_guid(const struct efi_guid *a, const struct efi_guid *b)
{
    for (unsigned k = 0; k < 16; k++) if (((const uint8_t *)a)[k] != ((const uint8_t *)b)[k]) return false;
    return true;
}

/* What the loader left for the image it started, or NULL */
static const struct ab_handoff *handed_over(const struct efi_system_table *st)
{
    for (uint64_t i = 0; i < st->nconfig; i++)
        if (same_guid(&st->config[i].guid, &GUID_AB_HANDOFF)) return st->config[i].table;
    return NULL;
}

static int x86_ab_handoff_slot(const struct efi_system_table *st)
{
    const struct ab_handoff *ho = handed_over(st);
    return ho ? ho->slot : AB_SLOT_A;
}

static uint32_t mem_type(uint32_t efi_type)
{
    switch (efi_type) {
    case EFI_LOADER_CODE: case EFI_LOADER_DATA: case EFI_BS_CODE: case EFI_BS_DATA: case EFI_CONVENTIONAL:
        return BOOT_MEM_USABLE;                     /* free once boot services are gone */
    case EFI_ACPI_RECLAIM: return BOOT_MEM_ACPI;
    case EFI_ACPI_NVS:     return BOOT_MEM_ACPI_NVS;
    case EFI_MMIO: case EFI_MMIO_PORTS: return 0;   /* not memory */
    default:               return BOOT_MEM_RESERVED;    /* runtime services, unusable, persistent, unknown */
    }
}

/* The firmware's memory map as a source for ram_build(): descriptors of 'dsize' bytes, those that are not
 * memory left out as empty */
struct efi_map { const uint8_t *map; uint64_t n, dsize; };

static bool efi_entry_of(void *ctx, uint32_t i, struct boot_mem *out)
{
    const struct efi_map *m = ctx;
    if (i >= m->n) return false;
    const struct efi_mem_desc *d = (const struct efi_mem_desc *)(m->map + i * m->dsize);
    out->type = mem_type(d->type);
    out->base = d->phys;
    out->size = out->type ? d->pages << 12 : 0;
    return true;
}

/* The map into bi->mem (ramrange.h); the kernel sorts and joins it. Returns the usable bytes left out because
 * there were more ranges than fit: memory that is not listed is simply never used. */
static uint64_t convert_memory_map(struct boot_info *bi, const uint8_t *map, uint64_t size, uint64_t dsize)
{
    struct efi_map m;
    m.map = map;
    m.dsize = dsize;
    m.n = size / dsize;
    return ram_build(bi->mem, &bi->nmem, BOOT_MEM_MAX, efi_entry_of, &m);
}

efi_status efi_main(efi_handle image, struct efi_system_table *st, uint8_t *loaded)
{
    struct efi_boot_services *bs = st->boot;
    uint64_t file_size = (uint64_t)(_load_end - _start), image_size = (uint64_t)(_end - _start);
    /* a clean screen: the stage says something only when it cannot go on (BOOT.LOG has its steps) */
    uint64_t entered = rdtsc();
    if (st->con_out) st->con_out->clear_screen(st->con_out);
    bs->set_watchdog_timer(0, 0, 0, NULL);
    bs->stall(10000);                                   /* the processor's time stamp counter against 10 ms */
    uint64_t per_ms = (rdtsc() - entered) / 10;

    /* The firmware loaded this image: it is the loader, and the system slots come first. An image that was
     * started from a slot lies elsewhere and does not look again. Before the log files, which the started image
     * writes. */
    struct efi_loaded_image *li = NULL;
    if (EFI_ERROR(bs->handle_protocol(image, &GUID_LOADED_IMAGE, (void **)&li))) li = NULL;
    const char *slot_why = NULL;
    bool started = false;
    if (li && li->image_base == loaded) {
        efi_status r = start_slot(image, st, &slot_why, &started);
        if (started) return r;
    }

    /* Where the kernel will live: 2 MB aligned (it is mapped with 2 MB pages), below 4 GB */
    uint8_t *block = pages_below_4g(bs, image_size + 0x200000);
    struct boot_info *bi = pages_below_4g(bs, sizeof(*bi));
    if (!block || !bi) return fail(st, u"MeoOS: not enough memory below 4 GB\r\n", EFI_BUFFER_TOO_SMALL);
    uint8_t *dst = (uint8_t *)(((uint64_t)block + 0x1fffff) & ~0x1fffffull);
    zero(bi, sizeof(*bi));
    bi->magic = BOOT_INFO_MAGIC;
    struct efi_log log;
    efi_log_start(bs, li ? li->device : NULL, &log);
    if (!log.root) say(st, u"MeoOS: the boot partition cannot be opened: no log files\r\n");
    uint64_t files_done = rdtsc();
    bi->bootlog_phys = (uint64_t)log.area;
    efi_log_line(&log, "stage started, image at 0x", "", (uint64_t)loaded);
    if (li && li->image_base != loaded) efi_log_line(&log, x86_ab_handoff_slot(st) ? "this is the image of system slot B"
                                                                             : "this is the image of system slot A", NULL, 0);
    if (slot_why) efi_log_line(&log, slot_why, NULL, 0);
    for (uint64_t i = 0; i < st->nconfig; i++) {
        const struct efi_guid *g = &st->config[i].guid;
        bool v2 = true, v1 = true;
        for (unsigned k = 0; k < 16; k++) {
            if (((const uint8_t *)g)[k] != ((const uint8_t *)&GUID_ACPI_20)[k]) v2 = false;
            if (((const uint8_t *)g)[k] != ((const uint8_t *)&GUID_ACPI_10)[k]) v1 = false;
        }
        if (v2 || (v1 && !bi->rsdp)) bi->rsdp = (uint64_t)st->config[i].table;
    }
    efi_log_line(&log, "ACPI RSDP at 0x", "", bi->rsdp);
    find_framebuffer(bs, st, bi, &log);
    if (bi->have_fb) efi_log_line(&log, "framebuffer at 0x", "", bi->fb.addr);
    else efi_log_line(&log, "no linear framebuffer", NULL, 0);
    find_boot_disk(bs, image, bi);
    efi_log_line(&log, bi->have_boot_disk ? "started from a GPT disk" : "not started from a GPT disk", NULL, 0);
    if (per_ms) {                                       /* the counter runs from the reset of the processor */
        char t[96];
        char *p = put_text(t, "loader: entered ");
        p = put_number(p, entered / per_ms);
        p = put_text(p, " ms after reset, log files ");
        p = put_number(p, (files_done - entered) / per_ms);
        p = put_text(p, " ms, handing over after ");
        p = put_number(p, (rdtsc() - entered) / per_ms);
        p = put_text(p, " ms");
        *p = 0;
        efi_log_line(&log, t, NULL, 0);
    }
    efi_log_line(&log, "leaving the firmware", NULL, 0);     /* nothing may allocate after the map is taken */

    /* The memory map, then leave boot services. The map's key must be current, so nothing may allocate in
     * between; if the firmware changed the map anyway, the specification says to fetch it once more. */
    uint64_t map_size = 0, key, dsize = 0;
    uint32_t dver;
    bs->get_memory_map(&map_size, NULL, &key, &dsize, &dver);
    uint64_t cap = map_size + 32 * (dsize ? dsize : sizeof(struct efi_mem_desc));
    uint8_t *map = pages_below_4g(bs, cap);
    if (!map) return fail(st, u"MeoOS: no memory for the memory map\r\n", EFI_BUFFER_TOO_SMALL);
    copy(dst, loaded, file_size);                   /* the image, as it is in the file; .bss follows */
    zero(dst + file_size, image_size - file_size);
    /* started from a slot: what the loader said goes into the kernel's copy */
    const struct ab_handoff *ho = li && li->image_base != loaded ? handed_over(st) : NULL;
    if (ho) copy(dst + ((uint8_t *)&x86_ab_handoff - _start), ho, sizeof(x86_ab_handoff));
    efi_status s = 1;
    for (int tries = 0; tries < 2 && s; tries++) {
        map_size = cap;
        s = bs->get_memory_map(&map_size, map, &key, &dsize, &dver);
        if (!EFI_ERROR(s)) s = bs->exit_boot_services(image, key);
    }
    if (s) return fail(st, u"MeoOS: the firmware did not let go (ExitBootServices failed)\r\n", s);
    __asm__ volatile("cli");
    mark(bi, 0);                                    /* out of the firmware's hands, paging not yet ours */
    log.root = NULL;                                /* no file writes from here on: lines stay in the log area */
    uint64_t lost = convert_memory_map(bi, map, map_size, dsize);
    if (lost) efi_log_line(&log, "the memory map is full, usable bytes left out: ", "0x", lost);
    boot_info_seal(bi);
    void (*entry)(uint64_t, uint64_t) = (void (*)(uint64_t, uint64_t))(void *)(dst + (start64 - _start));
    entry((uint64_t)bi, BOOT_INFO_MAGIC);
    for (;;) { }
}
