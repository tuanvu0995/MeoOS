/* Kernel log: printed to the UART, kept in a ring buffer for dmesg and, whole, in the boot log (bootlog.h) */
#include "kernel.h"
#include "reliab.h"
#include "bootlog.h"

static char klog_buf[KLOG_SIZE];
static uint32_t klog_head;      /* total bytes written */

/* Uptime of the most recent lines, keyed by the position of their first byte (for the persistent log) */
#define KLOG_STAMPS 2048
static uint32_t stamp_pos[KLOG_STAMPS], stamp_ms[KLOG_STAMPS], stamp_n;

/* The time of a log line. Before the first timer tick (interrupts are off then) the platform's clock is read, so
 * that the early boot has real times too: 0 until that clock is calibrated. */
uint32_t klog_time_ms(void)
{
    uint32_t t = ticks;
    return t ? (uint32_t)((uint64_t)t * 1000 / TICK_HZ) : (uint32_t)(platform_time_us() / 1000);
}
static bool at_line_start = true;

static void klog_putc(void *ctx, char c)
{
    if (at_line_start) {
        stamp_pos[stamp_n % KLOG_STAMPS] = klog_head;
        stamp_ms[stamp_n % KLOG_STAMPS] = klog_time_ms();
        stamp_n++;
        at_line_start = false;
    }
    if (c == '\n') at_line_start = true;
    klog_buf[klog_head++ % KLOG_SIZE] = c;
    bootlog_putc(c);
    if (c == '\n') platform_console_putc('\r');
    platform_console_putc(c);
}

void kprintf(const char *fmt, ...)
{
    va_list ap;
    irq_state_t f = arch_irq_save();
    va_start(ap, fmt);
    kvfmt(klog_putc, NULL, fmt, ap);
    va_end(ap);
    arch_irq_restore(f);
}

void kvprintf(const char *fmt, va_list ap)
{
    irq_state_t f = arch_irq_save();
    kvfmt(klog_putc, NULL, fmt, ap);
    arch_irq_restore(f);
}

int klog_read(char *out, int max)
{
    irq_state_t f = arch_irq_save();
    uint32_t len = klog_head < KLOG_SIZE ? klog_head : KLOG_SIZE;
    uint32_t start = klog_head - len;
    int n = 0;
    for (uint32_t i = 0; i < len && n < max; i++)
        out[n++] = klog_buf[(start + i) % KLOG_SIZE];
    arch_irq_restore(f);
    return n;
}

uint32_t klog_unread(const struct klog_cursor *c)
{
    uint32_t n = klog_head - c->pos;
    return n > KLOG_SIZE ? KLOG_SIZE : n;
}

int klog_next_line(struct klog_cursor *c, char *out, int max, uint32_t *ms)
{
    irq_state_t f = arch_irq_save();
    int r = -1;
    if (klog_head - c->pos > KLOG_SIZE) {       /* the ring lapped us: resume at the next line start */
        uint32_t keep = klog_head - KLOG_SIZE;
        c->lost += keep - c->pos;
        c->pos = keep;
        while (c->pos != klog_head && klog_buf[c->pos % KLOG_SIZE] != '\n') { c->pos++; c->lost++; }
        if (c->pos != klog_head) { c->pos++; c->lost++; }
    }
    uint32_t end = c->pos;
    while (end != klog_head && klog_buf[end % KLOG_SIZE] != '\n') end++;
    if (end != klog_head) {                     /* a complete line */
        uint32_t len = end - c->pos;
        for (uint32_t i = 0; i < len && i < (uint32_t)max - 1; i++) out[i] = klog_buf[(c->pos + i) % KLOG_SIZE];
        out[len < (uint32_t)max - 1 ? len : (uint32_t)max - 1] = 0;
        *ms = ticks;                            /* fallback if the stamp was overwritten */
        for (int i = 0; i < KLOG_STAMPS; i++)
            if (stamp_pos[i] == c->pos && (stamp_n || i == 0)) { *ms = stamp_ms[i]; break; }
        c->pos = end + 1;
        r = (int)(len < (uint32_t)max - 1 ? len : (uint32_t)max - 1);
    }
    arch_irq_restore(f);
    return r;
}

int tty_getc(struct tty *t)
{
    return t->getc(t);
}

/* ---- formatted output to a tty ---- */
struct tbuf { struct tty *t; char buf[96]; int n; };

static void tbuf_put(void *ctx, char c)
{
    struct tbuf *b = ctx;
    b->buf[b->n++] = c;
    if (b->n == (int)sizeof(b->buf)) { b->t->write(b->t, b->buf, b->n); b->n = 0; }
}

void tprintf(struct tty *t, const char *fmt, ...)
{
    struct tbuf b;
    b.t = t; b.n = 0;
    va_list ap;
    va_start(ap, fmt);
    kvfmt(tbuf_put, &b, fmt, ap);
    va_end(ap);
    if (b.n) t->write(t, b.buf, b.n);
}

void tputs(struct tty *t, const char *s)
{
    t->write(t, s, (int)strlen(s));
}
