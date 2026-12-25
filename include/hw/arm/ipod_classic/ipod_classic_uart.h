/*
 * S5L8702 UART controller (UC87xx), port 0: the dock connector's serial line.
 *
 * Ports sit 0x4000 apart from 0x3CC00000; the model covers port 0.
 *
 *   +0x00  ULCON     line control: data bits 1..0, stop bits 2, parity 5..3
 *   +0x04  UCON      control: RX mode 1..0, TX mode 3..2, loopback 5,
 *                    RX timeout 7, clock select 10, interrupt enables 11..16
 *                    (RX timeout, RX, TX, error, modem, autobaud), autobaud
 *                    start 17
 *   +0x08  UFCON     FIFO enable 0, RX/TX FIFO reset 1/2, RX trigger 5..4
 *   +0x0c  UMCON     modem control
 *   +0x10  UTRSTAT   RX ready 0, TX buffer empty 1, TX empty 2, interrupt
 *                    status 8..3 (RX timeout, RX, TX, error, modem,
 *                    autobaud); write 1 to clear the status bits
 *   +0x14  UERSTAT   overrun 0, parity 1, framing 2, break 3
 *   +0x18  UFSTAT    RX count 3..0, TX count 7..4, RX full 8, TX full 9
 *   +0x1c  UMSTAT    modem status
 *   +0x20  UTXH      transmit
 *   +0x24  URXH      receive
 *   +0x28  UBRDIV    bit width is (UBRDIV + 1) * 16 UCLK ticks
 *   +0x2c  UABRCNT   last autobaud low-pulse length, in UCLK ticks
 *   +0x30  UABRSTAT  autobaud state: 0 idle since reset, 1 ready, 2 counting
 *   +0x34  UBRCONTX  per-bit 1/16 width adjust, two bits per frame bit
 *   +0x38  UBRCONRX  the same for the receiver
 *
 * Register layout based on Rockbox's firmware/export/uc87xx.h by Cástor
 * Muñoz, GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_IPOD_CLASSIC_UART_H
#define HW_ARM_IPOD_CLASSIC_UART_H

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_UART "s5l8702.uart"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicUARTState, IPOD_CLASSIC_UART)

#define S5L8702_UART_PORT_SIZE   0x4000
#define S5L8702_UART_FIFO_SIZE   16
/* ECLK, Rockbox's IPOD6G_UART_CLK_HZ; Apple's init selects it (UCON bit 10). */
#define S5L8702_UART_CLK_HZ      12000000
/* Host bytes waiting to go onto the line. */
#define S5L8702_UART_LINE_QUEUE  4096

/* A line format: data bits 5..8, parity 'N' 'O' 'E' 'M' 'S', stop bits 1..2. */
typedef struct IPodClassicUARTFormat {
    uint8_t data_bits;
    uint8_t parity;
    uint8_t stop_bits;
} IPodClassicUARTFormat;

struct IPodClassicUARTState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    CharBackend chr;
    qemu_irq irq;

    uint32_t ulcon;
    uint32_t ucon;
    uint32_t ufcon;
    uint32_t umcon;
    uint32_t intstat;   /* UTRSTAT bits 8..3 */
    uint32_t uerstat;   /* errors since the last UERSTAT read */
    uint32_t ubrdiv;
    uint32_t uabrcnt;
    uint32_t uabrstat;
    uint32_t ubrcontx;
    uint32_t ubrconrx;

    uint8_t rx_fifo[S5L8702_UART_FIFO_SIZE];
    uint32_t rx_head;
    uint32_t rx_count;

    /*
     * The host end of the line. A chardev carries bytes without a rate, so
     * the host states its rate and format here (the machine's serial-rate
     * and serial-format properties).
     */
    uint32_t host_rate;
    IPodClassicUARTFormat host_format;

    /* Host bytes queued for the line, and the frame on the line. */
    uint8_t queue[S5L8702_UART_LINE_QUEUE];
    uint32_t queue_head;
    uint32_t queue_count;
    bool frame_busy;
    uint8_t frame_byte;
    bool frame_rx_on;
    uint32_t frame_ubrdiv;
    uint32_t frame_ubrcon;
    uint32_t frame_ulcon;
    /* The far end's line as the current frame started. */
    uint32_t frame_host_rate;
    IPodClassicUARTFormat frame_host_format;
    /* Picoseconds into the current frame where the receiver hunts again. */
    int64_t rx_resume_ps;
    /* When the current frame ends, on the virtual clock. */
    int64_t frame_due_ns;
    /* A late timer put frames into the FIFO in a burst since it was empty. */
    bool rx_burst;
    /* When the wait for the guest to read a full FIFO ends; 0 for none. */
    int64_t hold_until_ns;
    /* When the wait for the answer to an autobaud count ends; 0 for none. */
    int64_t ack_until_ns;
    QEMUTimer *frame_timer;
    QEMUTimer *timeout_timer;

    /* Counters for the machine's serial-line property. */
    uint64_t line_frames; /* host frames the line carried */
    uint64_t rx_bytes;
    uint64_t rx_errors;
    uint64_t rx_overruns;
    uint64_t tx_bytes;
    uint64_t tx_dropped;
    uint64_t autobauds;
};

/* Set the host's line rate (bits per second) and format. */
void ipod_classic_uart_set_host_line(IPodClassicUARTState *s, uint32_t rate,
                                     const IPodClassicUARTFormat *format);

/* The far end is pulled out: the frame and the queued bytes are gone. */
void ipod_classic_uart_cut_line(IPodClassicUARTState *s);

/* Parse "8N1"-style text into a format; returns false on malformed text. */
bool ipod_classic_uart_parse_format(const char *text,
                                    IPodClassicUARTFormat *format);

/* A one-line summary of the line as the guest programmed it, g_free it. */
char *ipod_classic_uart_describe(IPodClassicUARTState *s);

#endif
