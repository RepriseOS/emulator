/*
 * S5L8702 UART controller (UC87xx), port 0. See
 * include/hw/arm/ipod_classic/ipod_classic_uart.h for the register map.
 *
 * Port 0 is the dock connector's serial line, which carries Apple's iAP
 * accessory protocol. What Apple's 2.0.5 driver does with it, from static
 * disassembly:
 *
 *   - Init 0x08364a2c writes UCON 0x405, ULCON 3 (8N1), UMCON 1, UTRSTAT
 *     0x170 (clears status), UBRDIV 12 and UFCON 7.
 *   - 0x08364adc re-arms autobaud with UCON 0x35c85 unless bit 17 is set;
 *     0x0836481c writes UCON 0x15c85. The receiver stays enabled while
 *     autobaud runs.
 *   - The status handler 0x0836485c loops while UTRSTAT & 0x178. It reads
 *     UERSTAT once per pass, and a framing error re-arms autobaud.
 *   - On UTRSTAT bit 8 it reads UABRCNT and accepts 185..1375 ticks. It
 *     programs UBRDIV round(count / 16) - 1 with three snaps: 22..28 to 25,
 *     16..21 to 19 with UBRCONTX/RX 0xcc330, below 16 to 12. Outside that
 *     range it writes UBRDIV 12 and re-arms.
 *   - It acknowledges by writing the bits it handled back to UTRSTAT.
 *   - The ISR 0x0808e1d8 drains URXH while UTRSTAT bit 0 is set. TX writes
 *     UTXH and polls UTRSTAT bit 2.
 *
 * Because the handler loops until the status bits read clear, they latch on
 * an event and clear only on a write of 1. The RX bit latches when a byte
 * lands with the FIFO at or above its trigger level. UFCON bits 5..4 pick a
 * trigger of 4, 8, 12 or 16 bytes. The RX timeout bit latches three
 * character times after the last byte while the FIFO holds data. A status
 * bit latches only while its UCON enable is set. The interrupt line is high
 * while any of them is set.
 *
 * THE LINE. A chardev carries bytes and no rate, so the host states its rate
 * and format through the machine's serial-rate and serial-format properties.
 * Host bytes go onto the line one frame at a time, paced by a virtual-clock
 * timer at the host's rate, and queue behind it; a full RX FIFO overruns as
 * on hardware.
 *
 * QEMU's main loop on macOS sleeps in whole milliseconds, so the timer runs
 * late. Each frame is due one frame time after the one before, and a late
 * timer delivers every frame due by then. The guest gets a chance to run
 * where hardware gives it one. After a burst of late frames a full FIFO holds
 * the line until the guest reads it, for up to 5 ms. After an autobaud count
 * the line waits up to 5 ms for the guest to acknowledge it when the timer ran
 * late, as it does under -icount when a sleeping CPU wakes. A frame with an
 * error paces the next one from the present.
 *
 * Each frame is sampled the way the receiver would: from the falling edge of
 * the start bit, in the middle of every bit at the programmed rate (UBRDIV
 * and UBRCONRX) and format (ULCON). Matching settings give the byte back. A
 * rate more than about 5% off, or another format, gives a different byte,
 * parity, framing or break errors, or extra frames, as a real receiver sees
 * them. A receiver frame that runs past the end of a host frame samples the
 * next queued bytes, sent back to back, and the idle level after the last of
 * them. The receiver latches its settings when a host frame starts.
 *
 * AUTOBAUD. With UCON bit 17 set, the next start bit is measured. UABRCNT
 * gets the low pulse in 12 MHz UCLK ticks: the start bit and any zero data
 * bits after it. Rockbox's serial-6g.c converts that count to a rate with
 * 12000000 / count. UABRSTAT goes to ready, bit 17 clears and UTRSTAT bit 8
 * latches when the frame starts. The receiver also takes that frame at the
 * rate that was programmed when it started.
 *
 * TX goes to the chardev when the guest writes UTXH, sampled at the host's
 * rate and format the same way. The write does not block: bytes the far
 * end has no room for are dropped and counted. UTRSTAT reports the
 * transmitter empty at all times.
 *
 * UERSTAT returns the errors of every byte received since the last read and
 * clears them, which is what Apple's one read per pass needs. Rockbox reads
 * it before every byte and gets the errors on the first read.
 *
 * Bit meanings and timing rules based on Rockbox's firmware/export/uc87xx.h,
 * firmware/target/arm/uc87xx.c and
 * firmware/target/arm/s5l8702/ipod6g/serial-6g.c by Cástor Muñoz,
 * GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_uart.h"

#define ULCON      0x00
#define UCON       0x04
#define UFCON      0x08
#define UMCON      0x0c
#define UTRSTAT    0x10
#define UERSTAT    0x14
#define UFSTAT     0x18
#define UMSTAT     0x1c
#define UTXH       0x20
#define URXH       0x24
#define UBRDIV     0x28
#define UABRCNT    0x2c
#define UABRSTAT   0x30
#define UBRCONTX   0x34
#define UBRCONRX   0x38

#define UCON_RX_MODE(v)      ((v) & 3)
#define UCON_TX_MODE(v)      (((v) >> 2) & 3)
#define UCON_LOOPBACK        (1 << 5)
#define UCON_RX_TOUT_EN      (1 << 7)
#define UCON_RX_TOUT_INT     (1 << 11)
#define UCON_RX_INT          (1 << 12)
#define UCON_TX_INT          (1 << 13)
#define UCON_ERR_INT         (1 << 14)
#define UCON_MODEM_INT       (1 << 15)
#define UCON_ABR_INT         (1 << 16)
#define UCON_ABR_START       (1 << 17)

#define UFCON_FIFO_EN        (1 << 0)
#define UFCON_RX_RST         (1 << 1)
#define UFCON_TX_RST         (1 << 2)

#define UTRSTAT_RX_READY     (1 << 0)
#define UTRSTAT_TXBUF_EMPTY  (1 << 1)
#define UTRSTAT_TX_EMPTY     (1 << 2)
#define UTRSTAT_RX_TOUT      (1 << 3)
#define UTRSTAT_RX           (1 << 4)
#define UTRSTAT_TX           (1 << 5)
#define UTRSTAT_ERR          (1 << 6)
#define UTRSTAT_MODEM        (1 << 7)
#define UTRSTAT_ABR          (1 << 8)
#define UTRSTAT_INTS         0x1f8

#define UERSTAT_OVERRUN      (1 << 0)
#define UERSTAT_PARITY       (1 << 1)
#define UERSTAT_FRAME        (1 << 2)
#define UERSTAT_BREAK        (1 << 3)

#define UFSTAT_RX_FULL       (1 << 8)

#define UABRSTAT_READY       1

/* 1 start + 8 data + 1 parity + 2 stop. */
#define FRAME_MAX_BITS       12
/*
 * A host frame and the queued ones a receiver frame can run into. This
 * covers a host 80 times faster than the guest.
 */
#define WAVE_MAX_BITS        (80 * FRAME_MAX_BITS)
/* The most time a late frame timer catches up on. */
#define LINE_MAX_LATE_NS     (100 * SCALE_MS)
/* The longest wait for the guest to read a full FIFO. */
#define LINE_MAX_HOLD_NS     (5 * SCALE_MS)
/* Frames one receiver can find in one host frame. */
#define FRAME_MAX_OUT        6

/* ---- Frames and sampling ------------------------------------------------ */

typedef struct Wave {
    double edge[WAVE_MAX_BITS + 1];    /* bit i spans edge[i]..edge[i + 1] */
    int level[WAVE_MAX_BITS];
    int bits;
} Wave;

typedef struct Frame {
    uint8_t data;
    uint8_t err;
} Frame;

static unsigned format_bits(const IPodClassicUARTFormat *f)
{
    return 1 + f->data_bits + (f->parity != 'N') + f->stop_bits;
}

static IPodClassicUARTFormat ulcon_format(uint32_t ulcon)
{
    static const char parity[8] = { 'N', 'N', 'N', 'N', 'O', 'E', 'M', 'S' };

    return (IPodClassicUARTFormat) {
        .data_bits = (ulcon & 3) + 5,
        .parity = parity[(ulcon >> 3) & 7],
        .stop_bits = ((ulcon >> 2) & 1) + 1,
    };
}

static int parity_bit(const IPodClassicUARTFormat *f, uint8_t data)
{
    int ones = __builtin_popcount(data & ((1u << f->data_bits) - 1));

    switch (f->parity) {
    case 'O': return !(ones & 1);
    case 'E': return ones & 1;
    case 'M': return 1;
    default:  return 0;
    }
}

/*
 * Bit widths in seconds of one frame at the programmed rate. UBRCON holds
 * two bits per frame bit: 1 widens that bit by 1/16, 3 narrows it.
 */
static void programmed_widths(uint32_t ubrdiv, uint32_t ubrcon,
                              double width[FRAME_MAX_BITS])
{
    double step = (double)((ubrdiv & 0xffff) + 1);

    for (int i = 0; i < FRAME_MAX_BITS; i++) {
        double ticks = step * 16;

        switch ((ubrcon >> (2 * i)) & 3) {
        case 1: ticks += step; break;
        case 3: ticks -= step; break;
        default: break;
        }
        width[i] = ticks / S5L8702_UART_CLK_HZ;
    }
}

static void uniform_widths(uint32_t rate, double width[FRAME_MAX_BITS])
{
    for (int i = 0; i < FRAME_MAX_BITS; i++) {
        width[i] = 1.0 / rate;
    }
}

/* Append one frame of data to the waveform. */
static void build_wave(Wave *w, const IPodClassicUARTFormat *f, uint8_t data,
                       const double width[FRAME_MAX_BITS])
{
    int first = w->bits;
    int n = first;

    w->level[n++] = 0;
    for (int i = 0; i < f->data_bits; i++) {
        w->level[n++] = (data >> i) & 1;
    }
    if (f->parity != 'N') {
        w->level[n++] = parity_bit(f, data);
    }
    for (int i = 0; i < f->stop_bits; i++) {
        w->level[n++] = 1;
    }
    w->bits = n;
    if (!first) {
        w->edge[0] = 0;
    }
    for (int i = first; i < n; i++) {
        w->edge[i + 1] = w->edge[i] + width[i - first];
    }
}

static int wave_level(const Wave *w, double t)
{
    for (int i = 0; i < w->bits; i++) {
        if (t >= w->edge[i] && t < w->edge[i + 1]) {
            return w->level[i];
        }
    }
    return 1;   /* idle */
}

/* The first falling edge at or after t, or -1. */
static double next_falling_edge(const Wave *w, double t)
{
    for (int i = 0; i < w->bits; i++) {
        int before = i ? w->level[i - 1] : 1;

        if (before && !w->level[i] && w->edge[i] >= t) {
            return w->edge[i];
        }
    }
    return -1;
}

/*
 * Receive a waveform as a UART with format f and bit widths width would,
 * hunting for start bits from `from` up to `until`. Samples may run past
 * `until` into the rest of the waveform. Returns the number of frames found;
 * *resume is where the receiver hunts again.
 */
static int sample_wave(const Wave *w, const IPodClassicUARTFormat *f,
                       const double width[FRAME_MAX_BITS], double from,
                       double until, Frame out[FRAME_MAX_OUT], double *resume)
{
    int found = 0;
    double cursor = from;

    while (found < FRAME_MAX_OUT) {
        double start = next_falling_edge(w, cursor);
        double t;
        int bit = 0;
        bool all_zero = true;
        uint8_t data = 0;
        uint8_t err = 0;

        if (start < 0 || start >= until) {
            break;
        }
        /* The start bit has to read low in its middle. */
        t = start;
        if (wave_level(w, t + width[0] / 2)) {
            cursor = t + width[0] / 2;
            continue;
        }
        t += width[bit++];
        for (int i = 0; i < f->data_bits; i++, bit++) {
            int v = wave_level(w, t + width[bit] / 2);

            data |= v << i;
            all_zero &= !v;
            t += width[bit];
        }
        if (f->parity != 'N') {
            int v = wave_level(w, t + width[bit] / 2);

            if (v != parity_bit(f, data)) {
                err |= UERSTAT_PARITY;
            }
            all_zero &= !v;
            t += width[bit++];
        }
        /* The receiver checks the first stop bit and hunts again after it. */
        cursor = t + width[bit] / 2;
        if (!wave_level(w, cursor)) {
            err |= UERSTAT_FRAME;
            if (all_zero) {
                err |= UERSTAT_BREAK;
            }
        }
        out[found++] = (Frame) { .data = data, .err = err };
    }
    if (resume) {
        *resume = cursor;
    }
    return found;
}

/* The low pulse at the start of a frame, in UCLK ticks. */
static uint32_t low_pulse_ticks(const Wave *w)
{
    for (int i = 1; i < w->bits; i++) {
        if (w->level[i]) {
            return lround(w->edge[i] * S5L8702_UART_CLK_HZ);
        }
    }
    return lround(w->edge[w->bits] * S5L8702_UART_CLK_HZ);
}

/* ---- Interrupts and the RX FIFO --------------------------------------- */

static uint32_t enabled_ints(IPodClassicUARTState *s)
{
    uint32_t mask = 0;

    if (s->ucon & UCON_RX_TOUT_INT) {
        mask |= UTRSTAT_RX_TOUT;
    }
    if (s->ucon & UCON_RX_INT) {
        mask |= UTRSTAT_RX;
    }
    if (s->ucon & UCON_TX_INT) {
        mask |= UTRSTAT_TX;
    }
    if (s->ucon & UCON_ERR_INT) {
        mask |= UTRSTAT_ERR;
    }
    if (s->ucon & UCON_MODEM_INT) {
        mask |= UTRSTAT_MODEM;
    }
    if (s->ucon & UCON_ABR_INT) {
        mask |= UTRSTAT_ABR;
    }
    return mask;
}

static void uart_update_irq(IPodClassicUARTState *s)
{
    qemu_set_irq(s->irq, (s->intstat & enabled_ints(s)) != 0);
}

static void uart_latch(IPodClassicUARTState *s, uint32_t bits)
{
    s->intstat |= bits & enabled_ints(s);
    uart_update_irq(s);
}

static uint32_t rx_capacity(IPodClassicUARTState *s)
{
    return (s->ufcon & UFCON_FIFO_EN) ? S5L8702_UART_FIFO_SIZE : 1;
}

static uint32_t rx_trigger(IPodClassicUARTState *s)
{
    return (s->ufcon & UFCON_FIFO_EN) ? 4 * (((s->ufcon >> 4) & 3) + 1) : 1;
}

/* One character time at the programmed rate, in ns. */
static int64_t programmed_char_ns(IPodClassicUARTState *s)
{
    IPodClassicUARTFormat f = ulcon_format(s->ulcon);
    double width[FRAME_MAX_BITS];
    double total = 0;

    programmed_widths(s->ubrdiv, s->ubrconrx, width);
    for (unsigned i = 0; i < format_bits(&f); i++) {
        total += width[i];
    }
    return (int64_t)(total * NANOSECONDS_PER_SECOND);
}

static void rx_clear(IPodClassicUARTState *s)
{
    s->rx_head = 0;
    s->rx_count = 0;
    s->rx_burst = false;
    s->hold_until_ns = 0;
    timer_del(s->timeout_timer);
}

static void rx_push(IPodClassicUARTState *s, uint8_t data, uint8_t err)
{
    IPodClassicUARTFormat f = ulcon_format(s->ulcon);

    if (s->rx_count >= rx_capacity(s)) {
        s->uerstat |= UERSTAT_OVERRUN;
        s->rx_overruns++;
        uart_latch(s, UTRSTAT_ERR);
        return;
    }
    s->rx_fifo[(s->rx_head + s->rx_count) % S5L8702_UART_FIFO_SIZE] =
        data & ((1u << f.data_bits) - 1);
    s->rx_count++;
    s->rx_bytes++;
    if (err) {
        s->uerstat |= err;
        s->rx_errors++;
        uart_latch(s, UTRSTAT_ERR);
    }
    if (s->rx_count >= rx_trigger(s)) {
        uart_latch(s, UTRSTAT_RX);
    }
    timer_mod(s->timeout_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              3 * programmed_char_ns(s));
}

static void uart_timeout(void *opaque)
{
    IPodClassicUARTState *s = opaque;

    if (s->rx_count && (s->ucon & UCON_RX_TOUT_EN)) {
        uart_latch(s, UTRSTAT_RX_TOUT);
    }
}

/* ---- The host's end of the line --------------------------------------- */

static int64_t host_frame_ns(IPodClassicUARTState *s)
{
    return (int64_t)format_bits(&s->frame_host_format) *
           NANOSECONDS_PER_SECOND / s->frame_host_rate;
}

/* Put the next queued byte on the line, its start bit at start_ns. */
static void frame_start(IPodClassicUARTState *s, int64_t start_ns)
{
    double width[FRAME_MAX_BITS];
    Wave w;

    s->frame_byte = s->queue[s->queue_head];
    s->queue_head = (s->queue_head + 1) % S5L8702_UART_LINE_QUEUE;
    s->queue_count--;
    s->frame_busy = true;
    s->frame_rx_on = UCON_RX_MODE(s->ucon) != 0;
    s->frame_ubrdiv = s->ubrdiv;
    s->frame_ubrcon = s->ubrconrx;
    s->frame_ulcon = s->ulcon;
    /* The far end's line too: a change takes effect from the next frame. */
    s->frame_host_rate = s->host_rate;
    s->frame_host_format = s->host_format;

    /*
     * The count completes here, at the start bit's falling edge, so
     * UABRSTAT never reads 2 (counting). Apple's driver reads UABRCNT on
     * UTRSTAT bit 8 and never checks for counting; Rockbox's uc87xx.c
     * does, to recover from an abnormal state.
     */
    if (s->ucon & UCON_ABR_START) {
        uniform_widths(s->frame_host_rate, width);
        w.bits = 0;
        build_wave(&w, &s->frame_host_format, s->frame_byte, width);
        s->uabrcnt = low_pulse_ticks(&w);
        s->uabrstat = UABRSTAT_READY;
        s->ucon &= ~UCON_ABR_START;
        s->autobauds++;
        s->ack_until_ns = 0;
        uart_latch(s, UTRSTAT_ABR);
        /* The guest programs the rate while this frame is on the line. */
        start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    s->frame_due_ns = start_ns + host_frame_ns(s);
    timer_mod(s->frame_timer, s->frame_due_ns);
}

static void frame_end(void *opaque)
{
    IPodClassicUARTState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t late = now - s->frame_due_ns;
    int64_t next = MAX(s->frame_due_ns, now - LINE_MAX_LATE_NS);

    if (late >= host_frame_ns(s)) {
        s->rx_burst = true;
    }
    /* The burst filled the FIFO, not the guest: let the guest drain it. */
    if (s->rx_burst && s->rx_count >= rx_capacity(s)) {
        if (!s->hold_until_ns) {
            s->hold_until_ns = now + LINE_MAX_HOLD_NS;
        }
        if (now < s->hold_until_ns) {
            timer_mod(s->frame_timer, now + host_frame_ns(s));
            return;
        }
    }

    /*
     * With -icount the clock jumps when a sleeping CPU wakes, past the frame
     * in which the guest answers an autobaud count. A late frame waits for
     * the answer, for up to LINE_MAX_HOLD_NS.
     */
    if ((s->intstat & UTRSTAT_ABR) && late > 20 * SCALE_US) {
        if (!s->ack_until_ns) {
            s->ack_until_ns = now + LINE_MAX_HOLD_NS;
        }
        if (now < s->ack_until_ns) {
            timer_mod(s->frame_timer, now + host_frame_ns(s));
            return;
        }
    }

    if (s->frame_rx_on && !(s->ucon & UCON_LOOPBACK)) {
        IPodClassicUARTFormat f = ulcon_format(s->frame_ulcon);
        double host[FRAME_MAX_BITS], rx[FRAME_MAX_BITS];
        Frame out[FRAME_MAX_OUT];
        double length, reach, resume;
        Wave w;
        int n;

        /*
         * Queued bytes follow back to back, so a receiver frame that runs
         * past this one samples their bits; the receiver then starts hunting
         * in the frame where it left off.
         */
        w.bits = 0;
        uniform_widths(s->frame_host_rate, host);
        build_wave(&w, &s->frame_host_format, s->frame_byte, host);
        length = w.edge[w.bits];
        programmed_widths(s->frame_ubrdiv, s->frame_ubrcon, rx);
        reach = length;
        for (unsigned i = 0; i < format_bits(&f); i++) {
            reach += rx[i];
        }
        for (uint32_t i = 0; i < s->queue_count && w.edge[w.bits] < reach &&
                             w.bits + FRAME_MAX_BITS <= WAVE_MAX_BITS; i++) {
            build_wave(&w, &s->frame_host_format,
                       s->queue[(s->queue_head + i) % S5L8702_UART_LINE_QUEUE],
                       host);
        }
        n = sample_wave(&w, &f, rx, s->rx_resume_ps / 1e12, length, out,
                        &resume);
        s->rx_resume_ps = s->queue_count && resume > length
                          ? llround((resume - length) * 1e12) : 0;
        for (int i = 0; i < n; i++) {
            rx_push(s, out[i].data, out[i].err);
            if (out[i].err) {
                /* The guest gets the next frame's time to answer an error. */
                next = now;
            }
        }
    } else {
        s->rx_resume_ps = 0;
    }
    s->frame_busy = false;
    s->line_frames++;
    if (s->queue_count) {
        frame_start(s, next);
    }
    qemu_chr_fe_accept_input(&s->chr);
}

static int uart_can_receive(void *opaque)
{
    IPodClassicUARTState *s = opaque;

    return S5L8702_UART_LINE_QUEUE - s->queue_count;
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    IPodClassicUARTState *s = opaque;

    for (int i = 0; i < size && s->queue_count < S5L8702_UART_LINE_QUEUE; i++) {
        s->queue[(s->queue_head + s->queue_count) % S5L8702_UART_LINE_QUEUE] =
            buf[i];
        s->queue_count++;
    }
    if (!s->frame_busy && s->queue_count) {
        frame_start(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void uart_transmit(IPodClassicUARTState *s, uint8_t data)
{
    IPodClassicUARTFormat f = ulcon_format(s->ulcon);
    double tx[FRAME_MAX_BITS], host[FRAME_MAX_BITS];
    Frame out[FRAME_MAX_OUT];
    Wave w;
    int n;

    s->tx_bytes++;
    if (s->ucon & UCON_LOOPBACK) {
        if (UCON_RX_MODE(s->ucon)) {
            rx_push(s, data, 0);
        }
        return;
    }
    programmed_widths(s->ubrdiv, s->ubrcontx, tx);
    w.bits = 0;
    build_wave(&w, &f, data, tx);
    uniform_widths(s->host_rate, host);
    n = sample_wave(&w, &s->host_format, host, 0, w.edge[w.bits], out, NULL);
    /*
     * Non-blocking: a far end that stops reading loses bytes and the VM
     * keeps running.
     */
    for (int i = 0; i < n; i++) {
        if (qemu_chr_fe_write(&s->chr, &out[i].data, 1) != 1) {
            s->tx_dropped++;
        }
    }
}

/* ---- Registers ---------------------------------------------------------- */

static uint64_t ipod_classic_uart_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    IPodClassicUARTState *s = opaque;
    uint32_t v;

    switch (offset) {
    case ULCON:
        return s->ulcon;
    case UCON:
        return s->ucon;
    case UFCON:
        return s->ufcon;
    case UMCON:
        return s->umcon;
    case UTRSTAT:
        return (s->rx_count ? UTRSTAT_RX_READY : 0) | UTRSTAT_TXBUF_EMPTY |
               UTRSTAT_TX_EMPTY | s->intstat;
    case UERSTAT:
        v = s->uerstat;
        s->uerstat = 0;
        return v;
    case UFSTAT:
        return s->rx_count >= S5L8702_UART_FIFO_SIZE ? UFSTAT_RX_FULL
                                                     : s->rx_count;
    case UMSTAT:
        return 0;
    case UTXH:
        return 0;
    case URXH:
        if (!s->rx_count) {
            return 0;
        }
        v = s->rx_fifo[s->rx_head];
        s->rx_head = (s->rx_head + 1) % S5L8702_UART_FIFO_SIZE;
        s->rx_count--;
        s->hold_until_ns = 0;
        if (!s->rx_count) {
            s->rx_burst = false;
            timer_del(s->timeout_timer);
        }
        return v;
    case UBRDIV:
        return s->ubrdiv;
    case UABRCNT:
        return s->uabrcnt;
    case UABRSTAT:
        return s->uabrstat;
    case UBRCONTX:
        return s->ubrcontx;
    case UBRCONRX:
        return s->ubrconrx;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: read  (size %d, offset 0x%04"
                      HWADDR_PRIx ")\n", TYPE_IPOD_CLASSIC_UART, size, offset);
        return 0;
    }
}

static void ipod_classic_uart_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    IPodClassicUARTState *s = opaque;
    uint32_t old;

    switch (offset) {
    case ULCON:
        s->ulcon = value & 0x7f;
        break;
    case UCON:
        old = s->ucon;
        s->ucon = value;
        if (!UCON_RX_MODE(s->ucon)) {
            /*
             * Disabling the receiver resets it, with its FIFO and the frame
             * it is shifting in (uc87xx.c).
             */
            rx_clear(s);
            s->frame_rx_on = false;
            s->rx_resume_ps = 0;
        }
        if ((s->ucon & (UCON_ABR_INT | UCON_ABR_START)) && !s->uabrstat) {
            s->uabrstat = UABRSTAT_READY;
        }
        if ((s->ucon & UCON_TX_INT) && !(old & UCON_TX_INT)) {
            uart_latch(s, UTRSTAT_TX);
        }
        uart_update_irq(s);
        break;
    case UFCON:
        if (value & UFCON_RX_RST) {
            rx_clear(s);
        }
        s->ufcon = value & ~(UFCON_RX_RST | UFCON_TX_RST);
        break;
    case UMCON:
        s->umcon = value;
        break;
    case UTRSTAT:
        s->intstat &= ~(value & UTRSTAT_INTS);
        uart_update_irq(s);
        break;
    case UTXH:
        if (UCON_TX_MODE(s->ucon)) {
            uart_transmit(s, value);
            uart_latch(s, UTRSTAT_TX);
        }
        break;
    case UBRDIV:
        s->ubrdiv = value & 0xffff;
        break;
    case UBRCONTX:
        s->ubrcontx = value & 0xffffff;
        break;
    case UBRCONRX:
        s->ubrconrx = value & 0xffffff;
        break;
    case UERSTAT:
    case UFSTAT:
    case UMSTAT:
    case URXH:
    case UABRCNT:
    case UABRSTAT:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to read-only offset 0x%02"
                      HWADDR_PRIx "\n", TYPE_IPOD_CLASSIC_UART, offset);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: write (size %d, offset 0x%04"
                      HWADDR_PRIx ", value 0x%08" PRIx64 ")\n",
                      TYPE_IPOD_CLASSIC_UART, size, offset, value);
        break;
    }
}

static const MemoryRegionOps ipod_classic_uart_ops = {
    .read = ipod_classic_uart_read,
    .write = ipod_classic_uart_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

/* ---- Host side ----------------------------------------------------------- */

void ipod_classic_uart_cut_line(IPodClassicUARTState *s)
{
    s->queue_head = 0;
    s->queue_count = 0;
    s->frame_busy = false;
    s->rx_resume_ps = 0;
    timer_del(s->frame_timer);
    qemu_chr_fe_accept_input(&s->chr);
}

void ipod_classic_uart_set_host_line(IPodClassicUARTState *s, uint32_t rate,
                                     const IPodClassicUARTFormat *format)
{
    s->host_rate = rate;
    s->host_format = *format;
}

bool ipod_classic_uart_parse_format(const char *text,
                                    IPodClassicUARTFormat *format)
{
    if (strlen(text) != 3 || text[0] < '5' || text[0] > '8' ||
        !strchr("NOEMS", text[1]) || (text[2] != '1' && text[2] != '2')) {
        return false;
    }
    *format = (IPodClassicUARTFormat) {
        .data_bits = text[0] - '0',
        .parity = text[1],
        .stop_bits = text[2] - '0',
    };
    return true;
}

static uint32_t programmed_rate(uint32_t ubrdiv, uint32_t ubrcon,
                                const IPodClassicUARTFormat *f)
{
    double width[FRAME_MAX_BITS];
    double total = 0;
    unsigned bits = format_bits(f);

    programmed_widths(ubrdiv, ubrcon, width);
    for (unsigned i = 0; i < bits; i++) {
        total += width[i];
    }
    return lround(bits / total);
}

char *ipod_classic_uart_describe(IPodClassicUARTState *s)
{
    IPodClassicUARTFormat f = ulcon_format(s->ulcon);

    return g_strdup_printf(
        "rx=%s tx=%s rate=%u tx_rate=%u format=%u%c%u ubrdiv=%u "
        "autobaud=%s abr_count=%u host_rate=%u host_format=%u%c%u "
        "fifo=%u queued=%u frames=%" PRIu64 " rx_bytes=%" PRIu64
        " rx_errors=%" PRIu64
        " overruns=%" PRIu64 " tx_bytes=%" PRIu64 " tx_dropped=%" PRIu64
        " autobauds=%" PRIu64,
        UCON_RX_MODE(s->ucon) ? "on" : "off",
        UCON_TX_MODE(s->ucon) ? "on" : "off",
        programmed_rate(s->ubrdiv, s->ubrconrx, &f),
        programmed_rate(s->ubrdiv, s->ubrcontx, &f),
        f.data_bits, f.parity, f.stop_bits, s->ubrdiv,
        (s->ucon & UCON_ABR_START) ? "armed" : "idle", s->uabrcnt,
        s->host_rate, s->host_format.data_bits, s->host_format.parity,
        s->host_format.stop_bits, s->rx_count, s->queue_count, s->line_frames,
        s->rx_bytes, s->rx_errors, s->rx_overruns, s->tx_bytes,
        s->tx_dropped, s->autobauds);
}

/* ---- Device ---------------------------------------------------------------- */

static void ipod_classic_uart_reset(DeviceState *dev)
{
    IPodClassicUARTState *s = IPOD_CLASSIC_UART(dev);

    s->ulcon = 0;
    s->ucon = 0;
    s->ufcon = 0;
    s->umcon = 0;
    s->intstat = 0;
    s->uerstat = 0;
    s->ubrdiv = 0;
    s->uabrcnt = 0;
    s->uabrstat = 0;
    s->ubrcontx = 0;
    s->ubrconrx = 0;
    rx_clear(s);
    s->queue_head = 0;
    s->queue_count = 0;
    s->frame_busy = false;
    s->rx_resume_ps = 0;
    s->ack_until_ns = 0;
    timer_del(s->frame_timer);
    uart_update_irq(s);
}

static void ipod_classic_uart_realize(DeviceState *dev, Error **errp)
{
    IPodClassicUARTState *s = IPOD_CLASSIC_UART(dev);

    s->frame_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, frame_end, s);
    s->timeout_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, uart_timeout, s);
    qemu_chr_fe_set_handlers(&s->chr, uart_can_receive, uart_receive, NULL,
                             NULL, s, NULL, true);
}

static void ipod_classic_uart_init(Object *obj)
{
    IPodClassicUARTState *s = IPOD_CLASSIC_UART(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    /* Set here, outside reset: the host's line settings survive a guest reset. */
    s->host_rate = 57600;
    s->host_format = (IPodClassicUARTFormat) { 8, 'N', 1 };
    s->frame_host_rate = s->host_rate;
    s->frame_host_format = s->host_format;
    memory_region_init_io(&s->iomem, obj, &ipod_classic_uart_ops, s,
                          TYPE_IPOD_CLASSIC_UART, S5L8702_UART_PORT_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static const VMStateDescription vmstate_ipod_classic_uart = {
    .name = TYPE_IPOD_CLASSIC_UART,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32(ulcon, IPodClassicUARTState),
        VMSTATE_UINT32(ucon, IPodClassicUARTState),
        VMSTATE_UINT32(ufcon, IPodClassicUARTState),
        VMSTATE_UINT32(umcon, IPodClassicUARTState),
        VMSTATE_UINT32(intstat, IPodClassicUARTState),
        VMSTATE_UINT32(uerstat, IPodClassicUARTState),
        VMSTATE_UINT32(ubrdiv, IPodClassicUARTState),
        VMSTATE_UINT32(uabrcnt, IPodClassicUARTState),
        VMSTATE_UINT32(uabrstat, IPodClassicUARTState),
        VMSTATE_UINT32(ubrcontx, IPodClassicUARTState),
        VMSTATE_UINT32(ubrconrx, IPodClassicUARTState),
        VMSTATE_UINT8_ARRAY(rx_fifo, IPodClassicUARTState,
                            S5L8702_UART_FIFO_SIZE),
        VMSTATE_UINT32(rx_head, IPodClassicUARTState),
        VMSTATE_UINT32(rx_count, IPodClassicUARTState),
        VMSTATE_UINT8_ARRAY(queue, IPodClassicUARTState,
                            S5L8702_UART_LINE_QUEUE),
        VMSTATE_UINT32(queue_head, IPodClassicUARTState),
        VMSTATE_UINT32(queue_count, IPodClassicUARTState),
        VMSTATE_BOOL(frame_busy, IPodClassicUARTState),
        VMSTATE_UINT8(frame_byte, IPodClassicUARTState),
        VMSTATE_BOOL(frame_rx_on, IPodClassicUARTState),
        VMSTATE_UINT32(frame_ubrdiv, IPodClassicUARTState),
        VMSTATE_UINT32(frame_ubrcon, IPodClassicUARTState),
        VMSTATE_UINT32(frame_ulcon, IPodClassicUARTState),
        VMSTATE_INT64(rx_resume_ps, IPodClassicUARTState),
        VMSTATE_INT64(frame_due_ns, IPodClassicUARTState),
        VMSTATE_BOOL(rx_burst, IPodClassicUARTState),
        VMSTATE_INT64(hold_until_ns, IPodClassicUARTState),
        VMSTATE_INT64(ack_until_ns, IPodClassicUARTState),
        VMSTATE_UINT32(host_rate, IPodClassicUARTState),
        VMSTATE_UINT8(host_format.data_bits, IPodClassicUARTState),
        VMSTATE_UINT8(host_format.parity, IPodClassicUARTState),
        VMSTATE_UINT8(host_format.stop_bits, IPodClassicUARTState),
        VMSTATE_UINT32(frame_host_rate, IPodClassicUARTState),
        VMSTATE_UINT8(frame_host_format.data_bits, IPodClassicUARTState),
        VMSTATE_UINT8(frame_host_format.parity, IPodClassicUARTState),
        VMSTATE_UINT8(frame_host_format.stop_bits, IPodClassicUARTState),
        VMSTATE_TIMER_PTR(frame_timer, IPodClassicUARTState),
        VMSTATE_TIMER_PTR(timeout_timer, IPodClassicUARTState),
        VMSTATE_END_OF_LIST()
    }
};

static Property ipod_classic_uart_properties[] = {
    DEFINE_PROP_CHR("chardev", IPodClassicUARTState, chr),
    DEFINE_PROP_END_OF_LIST(),
};

static void ipod_classic_uart_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ipod_classic_uart_realize;
    dc->reset = ipod_classic_uart_reset;
    dc->vmsd = &vmstate_ipod_classic_uart;
    dc->desc = "S5L8702 UART port 0 (dock serial)";
    device_class_set_props(dc, ipod_classic_uart_properties);
}

static const TypeInfo ipod_classic_uart_info = {
    .name          = TYPE_IPOD_CLASSIC_UART,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicUARTState),
    .instance_init = ipod_classic_uart_init,
    .class_init    = ipod_classic_uart_class_init,
};

static void ipod_classic_uart_register_types(void)
{
    type_register_static(&ipod_classic_uart_info);
}

type_init(ipod_classic_uart_register_types)
