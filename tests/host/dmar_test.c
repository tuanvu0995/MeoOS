/* Which VT-d unit covers a function (soc/qemu-pc/dmar_tables.c), on made-up ACPI tables: make -C tests/host */
#include "dmar_tables.h"
#include "test.h"
#include <stdbool.h>
#include <string.h>

static uint8_t mem[0x4000];
#define RSDP 0x100u
#define XSDT 0x200u
#define DMAR 0x1000u

static const void *map(void *ctx, uint64_t pa, size_t n)
{
    (void)ctx;
    return pa + n <= sizeof(mem) ? mem + pa : NULL;
}

static void put(uint32_t at, uint64_t v, int bytes) { for (int i = 0; i < bytes; i++) mem[at + i] = (uint8_t)(v >> 8 * i); }

static void seal(uint32_t at, uint32_t len, uint32_t where)
{
    uint8_t s = 0;
    mem[where] = 0;
    for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + mem[at + i]);
    mem[where] = (uint8_t)-s;
}

/* A unit; with 'named' an endpoint scope for 00:02.0 */
static uint32_t drhd(uint32_t at, int flags, int segment, uint64_t regs, bool named)
{
    uint32_t size = named ? 24 : 16;
    put(at, 0, 2); put(at + 2, size, 2); put(at + 4, (uint64_t)flags, 1); put(at + 5, 0, 1);
    put(at + 6, (uint64_t)segment, 2); put(at + 8, regs, 8);
    if (named) { put(at + 16, 1, 1); put(at + 17, 8, 1); put(at + 18, 0, 3); put(at + 21, 0, 1); put(at + 22, 2, 1); put(at + 23, 0, 1); }
    return size;
}

static void tables(uint32_t dmar_len, const char *signature)
{
    memcpy(mem + RSDP, "RSD PTR ", 8);
    put(RSDP + 15, 2, 1); put(RSDP + 20, 36, 4); put(RSDP + 24, XSDT, 8);
    seal(RSDP, 20, RSDP + 8);
    seal(RSDP, 36, RSDP + 32);
    memcpy(mem + XSDT, "XSDT", 4);
    put(XSDT + 4, 44, 4); put(XSDT + 36, DMAR, 8);
    seal(XSDT, 44, XSDT + 9);
    memcpy(mem + DMAR, signature, 4);
    put(DMAR + 4, dmar_len, 4);
    seal(DMAR, dmar_len, DMAR + 9);
}

static enum dmar_result find(uint64_t *regs)
{
    const char *why;
    return dmar_find_unit(RSDP, map, NULL, 0, 0, 2 << 3, regs, &why);
}

int main(void)
{
    uint64_t regs;
    uint32_t n;
    SECTION("units");
    memset(mem, 0, sizeof(mem));
    n = 48;
    n += drhd(DMAR + n, 1, 0, 0xfed91000, false);       /* everything else */
    n += drhd(DMAR + n, 0, 0, 0xfed90000, true);        /* the GPU's own */
    tables(n, "DMAR");
    CHECK(find(&regs) == DMAR_UNIT && regs == 0xfed90000);
    memset(mem, 0, sizeof(mem));
    n = 48;
    n += drhd(DMAR + n, 1, 0, 0xfed91000, false);
    tables(n, "DMAR");
    CHECK(find(&regs) == DMAR_UNIT && regs == 0xfed91000);
    memset(mem, 0, sizeof(mem));
    n = 48;
    n += drhd(DMAR + n, 1, 1, 0xfed91000, false);       /* another segment */
    tables(n, "DMAR");
    CHECK(find(&regs) == DMAR_UNKNOWN);

    SECTION("no table, and what cannot be trusted");
    tables(n, "SSDT");
    CHECK(find(&regs) == DMAR_NONE);
    tables(n, "DMAR");
    mem[DMAR + 40] ^= 1;                                /* the checksum fails */
    CHECK(find(&regs) == DMAR_UNKNOWN);
    memset(mem, 0, sizeof(mem));
    put(DMAR + 48, 0, 2); put(DMAR + 50, 200, 2);       /* a structure longer than the table */
    tables(64, "DMAR");
    CHECK(find(&regs) == DMAR_UNKNOWN);
    memset(mem, 0, sizeof(mem));
    n = 48 + drhd(DMAR + 48, 0, 0, 0xfed90000, true);
    mem[DMAR + 48 + 17] = 0;                            /* a scope entry of no length */
    tables(n, "DMAR");
    CHECK(find(&regs) == DMAR_UNKNOWN);
    memset(mem, 0, sizeof(mem));
    tables(48, "DMAR");
    mem[RSDP + 2] = 'x';
    CHECK(find(&regs) == DMAR_UNKNOWN);
    return test_end("dmar");
}
