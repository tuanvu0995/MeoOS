/* PL011 console: interrupt-driven receive into a ring buffer, polled transmit. */
#include "kernel.h"
#include "soc.h"

#define UART_DR    (UART0_BASE + 0x00)
#define UART_FR    (UART0_BASE + 0x18)
#define UART_IMSC  (UART0_BASE + 0x38)
#define UART_ICR   (UART0_BASE + 0x44)
#define FR_RXFE    (1u << 4)
#define FR_TXFF    (1u << 5)

#define RX_SIZE 512
static volatile uint8_t rx_buf[RX_SIZE];
static volatile uint32_t rx_head, rx_tail;
static sem_t rx_sem;

void uart_putc_raw(char c)
{
    while (mmio_read32(UART_FR) & FR_TXFF) { }
    mmio_write32(UART_DR, (uint8_t)c);
}

static void uart_write(const char *s, int n)
{
    for (int i = 0; i < n; i++) {
        if (s[i] == '\n') uart_putc_raw('\r');
        uart_putc_raw(s[i]);
    }
}

void uart_init(void)
{
    sem_init(&rx_sem, 0);
    mmio_write32(UART_ICR, 0x7FF);
    mmio_write32(UART_IMSC, 1u << 4);               /* RXIM */
    gic_enable(IRQ_UART0);
}

void uart_isr(void)
{
    mmio_write32(UART_ICR, 1u << 4);               /* clear first: a byte that arrives while we drain raises it again */
    while (!(mmio_read32(UART_FR) & FR_RXFE)) {
        static uint8_t prev;
        uint8_t c = (uint8_t)mmio_read32(UART_DR);
        bool drop = c == '\n' && prev == '\r';      /* CR LF: one key */
        prev = c;
        if (!drop && rx_head - rx_tail < RX_SIZE) rx_buf[rx_head++ % RX_SIZE] = c;
    }
    sem_post(&rx_sem);
}

static int console_tty_avail(struct tty *t) { return (int)(rx_head - rx_tail); }

static int console_tty_getc(struct tty *t)
{
    for (;;) {
        irq_state_t f = arch_irq_save();
        if (rx_head != rx_tail) {
            int c = rx_buf[rx_tail++ % RX_SIZE];
            arch_irq_restore(f);
            return c;
        }
        arch_irq_restore(f);
        sem_wait(&rx_sem);
    }
}

/* Pieces of up to CON_CHUNK characters go out in one go (interrupts masked, so under the kernel lock):
 * tasks on several cores and kprintf() then mix their output by pieces, not character by character,
 * and a short write such as a prompt stays whole. */
#define CON_CHUNK 64
static void console_tty_write(struct tty *t, const char *s, int n)
{
    while (n > 0) {
        int k = n < CON_CHUNK ? n : CON_CHUNK;
        irq_state_t f = arch_irq_save();
        uart_write(s, k);
        arch_irq_restore(f);
        s += k;
        n -= k;
    }
}

static void console_tty_unread(struct tty *t, const char *s, int n)
{
    irq_state_t f = arch_irq_save();
    int room = (int)(RX_SIZE - (rx_head - rx_tail));
    if (n > room) n = room;                         /* the newest keys stay, as when the ring is full */
    rx_tail -= (uint32_t)n;
    for (int i = 0; i < n; i++) rx_buf[(rx_tail + (uint32_t)i) % RX_SIZE] = (uint8_t)s[i];
    arch_irq_restore(f);
    if (n) sem_post(&rx_sem);
}

struct tty console_tty = { .getc = console_tty_getc, .avail = console_tty_avail, .write = console_tty_write,
                           .term = &console_tty, .unread = console_tty_unread };
