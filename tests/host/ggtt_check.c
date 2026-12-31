/* Runs the render driver's own choice of a range of the global GTT (drivers/intel/execlists.c) on a table dumped by
 * the command ggttdump of a real machine (drivers/intel/render_c3os.c).
 *
 *   make -C tests/host OUT=<dir> <dir>/ggtt_check
 *   <dir>/ggtt_check ggtt.bin
 *
 * The dump holds the table and the display registers. The engines' and the fence registers are in a power domain the
 * dump does not wake: they are taken as unused here, and the engines' forcewake as acknowledged. The kernel on the
 * machine looks at them itself. Exit status: 0 a range is taken, 1 refused, 2 the file cannot be used. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "execlists.h"
#include "engine_regs.h"

static struct { char magic[8]; uint32_t entries, nregs; uint64_t ram_top; } head;
static uint32_t (*regs)[2];
static uint64_t *table;
static uint32_t ack_vdbox, ack_vebox;

static uint32_t h_rd(void *ctx, uint32_t reg)
{
    if (reg >= EL_GGTT_OFFSET && (reg - EL_GGTT_OFFSET) / 8 < head.entries) {
        uint64_t v = table[(reg - EL_GGTT_OFFSET) / 8];
        return reg & 4 ? (uint32_t)(v >> 32) : (uint32_t)v;
    }
    if (reg == EL_FW_ACK_VDBOX) return ack_vdbox;
    if (reg == EL_FW_ACK_VEBOX) return ack_vebox;
    for (uint32_t i = 0; i < head.nregs; i++)
        if (regs[i][0] == reg) return regs[i][1];
    return 0;
}

/* Only the forcewake of the video engines is ever written here */
static void h_wr(void *ctx, uint32_t reg, uint32_t v)
{
    uint32_t *ack = reg == EL_FW_REQ_VDBOX ? &ack_vdbox : reg == EL_FW_REQ_VEBOX ? &ack_vebox : NULL;
    if (ack) *ack = (*ack & ~(v >> 16)) | (v & v >> 16);
}

static uint64_t h_time(void *ctx) { static uint64_t now; return now += 1000; }
static void h_delay(void *ctx, uint32_t us) { }
static void h_lock(void *ctx) { }
static bool h_true(void *ctx) { return true; }
static void h_log(void *ctx, const char *what, uint32_t value) { printf("%s (0x%x)\n", what, (unsigned)value); }
static void h_entry(void *ctx, uint32_t index, uint64_t value)
{
    printf("  global GTT entry 0x%05x = 0x%016llx\n", (unsigned)index, (unsigned long long)value);
}

int main(int argc, char **argv)
{
    FILE *f = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if (!f || fread(&head, sizeof(head), 1, f) != 1 || memcmp(head.magic, "SENGGTT1", 8) || head.nregs > 4096 ||
        head.entries > 1u << 20 || !(regs = calloc(head.nregs + 1, sizeof(*regs))) ||
        fread(regs, sizeof(*regs), head.nregs, f) != head.nregs || !(table = calloc(head.entries + 1, 8)) ||
        fread(table, 8, head.entries, f) != head.entries) {
        fprintf(stderr, "usage: ggtt_check <file written by ggttdump>\n");
        return 2;
    }
    static struct igd_execlists e;
    struct igd_hw hw = { .rd = h_rd, .wr = h_wr, .time_us = h_time, .delay_us = h_delay, .sleep_ms = h_delay,
                         .dma_direct = h_true, .powered = h_true, .lock = h_lock, .unlock = h_lock, .log = h_log,
                         .entry = h_entry, .ggtt_entries = head.entries, .ram_top = head.ram_top };
    static const struct igd_mem mem;
    igd_execlists_init(&e, &hw, &mem);
    bool taken = igd_execlists_choose(&e);
    printf(taken ? "a range is taken: entry 0x%x\n" : "refused\n", (unsigned)e.ggtt);
    fclose(f);
    free(regs);
    free(table);
    return taken ? 0 : 1;
}
