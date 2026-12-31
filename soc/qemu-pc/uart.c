/* 16550 console on COM1: interrupt-driven receive into a ring buffer, polled transmit. */
#include "kernel.h"
#include "soc.h"

#define RBR 0       /* receive / transmit */
#define IER 1
#define FCR 2
#define LCR 3
#define MCR 4
#define LSR 5
#define SCR 7       /* scratch */

#define RX_SIZE 512
static volatile uint8_t rx_buf[RX_SIZE];
static volatile uint32_t rx_head, rx_tail;
static sem_t rx_sem;
static bool present;            /* a PC may have no serial port: an empty port reads as all ones */

void uart_putc_raw(char c)
{
    if (!present) return;
    while (!(inb(COM1_PORT + LSR) & 0x20)) { }      /* transmit holding register empty */
    outb(COM1_PORT + RBR, (uint8_t)c);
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
    outb(COM1_PORT + SCR, 0x5a);                    /* only a UART gives this back */
    present = inb(COM1_PORT + SCR) == 0x5a;
    if (!present) {                                 /* and its line stays quiet at the 8259 */
        outb(0x21, (uint8_t)(inb(0x21) | 1 << IRQ_COM1));
        return;
    }
    outb(COM1_PORT + IER, 0);
    outb(COM1_PORT + LCR, 0x80);        /* divisor latch */
    outb(COM1_PORT + 0, 1);             /* 115200 baud */
    outb(COM1_PORT + 1, 0);
    outb(COM1_PORT + LCR, 0x03);        /* 8N1 */
    outb(COM1_PORT + FCR, 0x07);        /* FIFO on and cleared, interrupt at 1 byte */
    outb(COM1_PORT + MCR, 0x0b);        /* DTR, RTS, OUT2 (gates the interrupt line) */
    outb(COM1_PORT + IER, 0x01);        /* received data */
}

void uart_isr(void)
{
    if (!present) return;                           /* an empty port always claims to have data */
    while (inb(COM1_PORT + LSR) & 1) {
        static uint8_t prev;
        uint8_t c = inb(COM1_PORT + RBR);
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
