/*
 * S5L8702 USB OTG core in device mode, with a host link. See
 * include/hw/arm/ipod_classic/ipod_classic_usb_otg.h for the register map.
 *
 * WHY THIS DEVICE EXISTS: plugging the iPod into a computer. With VBUS alone
 * (the PMU's USB power events) the firmware shows that it charges and stops
 * there; disk mode starts from SCSI commands that arrive over USB, so testing
 * a plug-in while music plays needs the controller and something on the host
 * end of the cable.
 *
 * What Apple's 2.0.5 driver does, and so what this model covers:
 *
 *   - Buffer DMA. GAHBCFG = 0x2b (DMA enable, INCR8, interrupts on), DCFG =
 *     0x40804, and every transfer is DIEPTSIZ/DOEPTSIZ plus a DMA address
 *     with bit 31 cleared (0x080fcd08). Data moves by DMA alone; the FIFO
 *     window at +0x1000 stays unused.
 *   - SETUP packets land in the EP0 OUT DMA buffer. The firmware arms EP0 OUT
 *     with DOEPTSIZ0 = 0x60080040 (three SETUPs, one packet, 64 bytes) and
 *     its handler takes 0x40 minus the remaining size as the byte count and
 *     the last 8 bytes as the packet (0x08076854, 0x080fc930).
 *   - "Connected" is GOTGCTL BSESVLD (bit 19) together with USB PHY +0x28
 *     bit 0 (0x080fcb7c); the device loop 0x0828afd8 leaves when it drops.
 *   - The D+/D- line state is read from HPRT bits 11..10. With the pull-up
 *     off the firmware waits for SE0 (0x080fd694); with it on, both lines
 *     high send it down the charger path (0x080fc5bc, 0x0828b294). The model
 *     reports J with a host attached and SE0 otherwise, so a VBUS-only plug
 *     looks like a cable whose far end stays silent.
 *   - GHWCFG1..4 are parsed into the controller object (0x0817e574).
 *     GHWCFG4 bit 25 picks the dedicated-FIFO paths, which skip the
 *     global-NAK retry dance of the shared-FIFO ones (0x080fca48).
 *
 * The GHWCFG values are ASSUMED until read from a 6G. They follow what
 * Rockbox's driver expects of this SoC (s5l87xx.h: 9 endpoints, internal DMA,
 * dedicated FIFOs, the endpoint direction map in its comment), with
 * GHWCFG2/3 from the S5L8720 values in devos50/qemu-ios.
 *
 * HOST LINK. A chardev carries framed requests from a host program. Every
 * well-formed request gets exactly one reply, and the device speaks only in
 * replies; a frame longer than 4096 bytes of payload gets one STALL reply
 * and the link drops what it buffered.
 *
 *   request  u8 op, u8 ep, u16 len (LE), len bytes
 *   reply    u8 status, u8 0, u16 len (LE), len bytes
 *            status 0 OK, 1 NAK, 2 STALL, 3 no device on the bus
 *
 *   'Q'  query: reply byte 0 bit 0 VBUS, bit 1 attached, bit 2 the device
 *        pulls up D+ (a host would see it), bit 3 a bus reset the firmware
 *        has yet to take (USBRST set), bit 4 EP0 idle: EP0 OUT armed and
 *        no EP0 completion waiting for the firmware; byte 1 the device
 *        address
 *   'A'  attach the host to the cable; 'D' detach it
 *   'R'  bus reset: USBRST, then ENUMDNE at high speed
 *   'S'  SETUP, 8 bytes, to EP0
 *   'I'  IN token(s) on endpoint ep for up to len bytes, with len carrying
 *        the size asked for (at least the endpoint's max packet size) and
 *        the request no payload: the reply holds whole packets and ends
 *        early on a short one or where the armed transfer ends; NAK while
 *        the endpoint is idle
 *   'O'  OUT data to endpoint ep, split into max-size packets; the reply is
 *        a u16 count of the bytes the endpoint took (0 for a zero-length
 *        packet), NAK while the endpoint is idle
 *
 * Bits 3 and 4 let a host keep pace with the guest. On hardware the firmware
 * takes a reset or a finished control transfer within microseconds, long
 * before any host sends the next request; under emulation a guest busy with
 * audio can lag the host's wall clock by tens of milliseconds, and Apple's
 * control state machine stalls a SETUP that overtakes the previous one.
 *
 * Closing the chardev detaches the host. VBUS comes from the PMU through the
 * "vbus" GPIO input; attaching without VBUS gives a dead bus, as on a real
 * cable.
 *
 * Register offsets and bit names based on Rockbox's
 * firmware/export/usb-designware.h by Michael Sparmann, Marcin Bukat and
 * Cástor Muñoz, and the SoC's USB configuration on Rockbox's
 * firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart van Adrichem,
 * both GPL-2.0-or-later.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "exec/address-spaces.h"
#include "migration/vmstate.h"
#include "hw/arm/ipod_classic/ipod_classic_usb_otg.h"

#define GSNPSID_VALUE   0x4f54271a
#define GHWCFG1_VALUE   0x00000264  /* EP1/3 IN, EP2/4 OUT, others both */
#define GHWCFG2_VALUE   0x7a8f60d0  /* internal DMA, 9 device endpoints */
#define GHWCFG3_VALUE   0x082000e8  /* 0x820-word FIFO, 19/10-bit sizes */
#define GHWCFG4_VALUE   0x1bf08024  /* dedicated FIFOs, 7 IN endpoints */
#define FIFO_DEPTH      0x820

#define GOTGCTL_BSESVLD     (1u << 19)
#define GOTGCTL_ASESVLD     (1u << 18)
#define GOTGCTL_CONIDSTS    (1u << 16)
#define GOTGINT_SESENDDET   (1u << 2)

#define GAHBCFG_GLBLINTRMSK (1u << 0)

#define GRSTCTL_CSRST       (1u << 0)
#define GRSTCTL_RXFFLSH     (1u << 4)
#define GRSTCTL_TXFFLSH     (1u << 5)
#define GRSTCTL_AHBIDLE     (1u << 31)

#define GINTSTS_OTGINT      (1u << 2)
#define GINTSTS_GINNAKEFF   (1u << 6)
#define GINTSTS_GOUTNAKEFF  (1u << 7)
#define GINTSTS_USBSUSP     (1u << 11)
#define GINTSTS_USBRST      (1u << 12)
#define GINTSTS_ENUMDNE     (1u << 13)
#define GINTSTS_IEPINT      (1u << 18)
#define GINTSTS_OEPINT      (1u << 19)
#define GINTSTS_SESSREQINT  (1u << 30)
#define GINTSTS_LATCHED     0xf0f0fc0au   /* the write-1-to-clear bits */

#define DCTL_SDIS           (1u << 1)
#define DCTL_GNPINNAKSTS    (1u << 2)
#define DCTL_GOUTNAKSTS     (1u << 3)
#define DCTL_SGNPINNAK      (1u << 7)
#define DCTL_CGNPINNAK      (1u << 8)
#define DCTL_SGOUTNAK       (1u << 9)
#define DCTL_CGOUTNAK       (1u << 10)
#define DCTL_WRITE_ONLY     (DCTL_SGNPINNAK | DCTL_CGNPINNAK | \
                             DCTL_SGOUTNAK | DCTL_CGOUTNAK)
#define DCTL_STATUS         (DCTL_GNPINNAKSTS | DCTL_GOUTNAKSTS)

#define DSTS_SUSPSTS        (1u << 0)
#define DSTS_ENUMSPD        (3u << 1)

#define DEPCTL_NAKSTS       (1u << 17)
#define DEPCTL_STALL        (1u << 21)
#define DEPCTL_USBACTEP     (1u << 15)
#define DEPCTL_CNAK         (1u << 26)
#define DEPCTL_SNAK         (1u << 27)
#define DEPCTL_SD0PID       (1u << 28)
#define DEPCTL_SD1PID       (1u << 29)
#define DEPCTL_EPDIS        (1u << 30)
#define DEPCTL_EPENA        (1u << 31)
#define DEPCTL_WRITE_ONLY   (DEPCTL_CNAK | DEPCTL_SNAK | DEPCTL_SD0PID | \
                             DEPCTL_SD1PID | DEPCTL_EPDIS)

#define DEPINT_XFERCOMPL    (1u << 0)
#define DEPINT_EPDISBLD     (1u << 1)
#define DOEPINT_SETUP       (1u << 3)
#define DIEPINT_INEPNAKEFF  (1u << 6)
#define DIEPINT_TXFEMP      (1u << 7)

#define HPRT_LINE_J         (1u << 10)    /* D+ high */

#define MICROFRAME_NS 125000

#define LINK_OK     0
#define LINK_NAK    1
#define LINK_STALL  2
#define LINK_NODEV  3

#define R(s, off) ((s)->reg[(off) / 4])

static bool otg_pullup(IPodClassicUSBOTGState *s)
{
    return s->vbus && !(R(s, OTG_DCTL) & DCTL_SDIS);
}

/* A host can see the device: VBUS, the cable, and the D+ pull-up. */
static bool otg_on_bus(IPodClassicUSBOTGState *s)
{
    return s->attached && otg_pullup(s);
}

static uint32_t otg_daint(IPodClassicUSBOTGState *s)
{
    uint32_t daint = 0;

    for (int n = 0; n < S5L8702_OTG_EPS; n++) {
        if (R(s, OTG_DIEPINT(n)) & R(s, OTG_DIEPMSK)) {
            daint |= 1u << n;
        }
        if (R(s, OTG_DOEPINT(n)) & R(s, OTG_DOEPMSK)) {
            daint |= 1u << (16 + n);
        }
    }
    return daint;
}

static uint32_t otg_gintsts(IPodClassicUSBOTGState *s)
{
    uint32_t v = s->gintsts;
    uint32_t daint = otg_daint(s) & R(s, OTG_DAINTMSK);

    if (R(s, OTG_GOTGINT)) {
        v |= GINTSTS_OTGINT;
    }
    if (R(s, OTG_DCTL) & DCTL_GNPINNAKSTS) {
        v |= GINTSTS_GINNAKEFF;
    }
    if (R(s, OTG_DCTL) & DCTL_GOUTNAKSTS) {
        v |= GINTSTS_GOUTNAKEFF;
    }
    if (daint & 0xffff) {
        v |= GINTSTS_IEPINT;
    }
    if (daint >> 16) {
        v |= GINTSTS_OEPINT;
    }
    return v;   /* bit 0, CurMod, reads 0: device mode */
}

static void otg_update_irq(IPodClassicUSBOTGState *s)
{
    qemu_set_irq(s->irq, (R(s, OTG_GAHBCFG) & GAHBCFG_GLBLINTRMSK) &&
                         (otg_gintsts(s) & R(s, OTG_GINTMSK)));
}

static unsigned otg_mps(uint32_t ctl, int ep)
{
    static const unsigned ep0_mps[] = { 64, 32, 16, 8 };

    return ep ? (ctl & 0x7ff) : ep0_mps[ctl & 3];
}

static void otg_dma(uint32_t addr, void *buf, unsigned len, bool to_guest)
{
    /* The firmware hands over its own addresses with bit 31 cleared. */
    address_space_rw(&address_space_memory, addr & 0x7fffffff,
                     MEMTXATTRS_UNSPECIFIED, buf, len, to_guest);
}

/* Write the held SETUP into the EP0 OUT buffer, as the armed core does. */
static void otg_deliver_setup(IPodClassicUSBOTGState *s)
{
    uint32_t tsiz = R(s, OTG_DOEPTSIZ(0));
    uint32_t xfer = tsiz & 0x7f;
    uint32_t supcnt = (tsiz >> 29) & 3;

    otg_dma(R(s, OTG_DOEPDMA(0)), s->setup, 8, true);
    R(s, OTG_DOEPDMA(0)) += 8;
    xfer = xfer >= 8 ? xfer - 8 : 0;
    supcnt = supcnt ? supcnt - 1 : 0;
    R(s, OTG_DOEPTSIZ(0)) = (tsiz & ~(0x7fu | (3u << 29))) | xfer |
                            (supcnt << 29);
    R(s, OTG_DOEPCTL(0)) &= ~DEPCTL_EPENA;
    /* A SETUP NAKs both directions of EP0 until the firmware clears them. */
    R(s, OTG_DOEPCTL(0)) |= DEPCTL_NAKSTS;
    R(s, OTG_DIEPCTL(0)) |= DEPCTL_NAKSTS;
    R(s, OTG_DOEPINT(0)) |= DOEPINT_SETUP;
    s->setup_pending = false;
}

static int otg_setup(IPodClassicUSBOTGState *s, const uint8_t *data)
{
    memcpy(s->setup, data, 8);
    R(s, OTG_DIEPCTL(0)) &= ~DEPCTL_STALL;
    R(s, OTG_DOEPCTL(0)) &= ~DEPCTL_STALL;
    s->setup_pending = true;
    if (R(s, OTG_DOEPCTL(0)) & DEPCTL_EPENA) {
        otg_deliver_setup(s);
    }
    return LINK_OK;
}

/*
 * An isochronous endpoint has one turn per frame: what the firmware arms now
 * moves in the next microframe at the earliest. A host program that is behind
 * would otherwise complete a transfer while the interrupt handler that armed it
 * still runs, which no bus does.
 */
static bool otg_iso_waits(uint32_t ctl, int64_t armed_ns)
{
    int64_t passed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - armed_ns;

    /* Negative after a snapshot was loaded. */
    return ((ctl >> 18) & 3) == 1 && passed >= 0 && passed < MICROFRAME_NS;
}

static int otg_in(IPodClassicUSBOTGState *s, int ep, uint8_t *buf,
                  unsigned maxlen, unsigned *len)
{
    uint32_t ctl = R(s, OTG_DIEPCTL(ep));
    uint32_t tsiz = R(s, OTG_DIEPTSIZ(ep));
    uint32_t xmask = ep ? 0x7ffff : 0x7f;
    uint32_t pmask = ep ? 0x3ff : 0x3;
    uint32_t xfer = tsiz & xmask;
    uint32_t pkts = (tsiz >> 19) & pmask;
    unsigned mps = otg_mps(ctl, ep);
    bool done = false;

    *len = 0;
    if (ctl & DEPCTL_STALL) {
        return LINK_STALL;
    }
    if (!(ctl & DEPCTL_EPENA) || (ctl & DEPCTL_NAKSTS) || !pkts || !mps ||
        maxlen < mps || otg_iso_waits(ctl, s->armed_ns[0][ep])) {
        return LINK_NAK;
    }
    while (pkts && *len + mps <= maxlen) {
        unsigned plen = MIN(mps, xfer);

        otg_dma(R(s, OTG_DIEPDMA(ep)), buf + *len, plen, false);
        R(s, OTG_DIEPDMA(ep)) += plen;
        xfer -= plen;
        pkts--;
        *len += plen;
        if (plen < mps) {
            done = true;
            break;
        }
    }
    if (!pkts) {
        done = true;
    }
    R(s, OTG_DIEPTSIZ(ep)) = (tsiz & ~(xmask | (pmask << 19))) | xfer |
                             (pkts << 19);
    if (done) {
        R(s, OTG_DIEPCTL(ep)) &= ~DEPCTL_EPENA;
        R(s, OTG_DIEPINT(ep)) |= DEPINT_XFERCOMPL;
    }
    return LINK_OK;
}

static int otg_out(IPodClassicUSBOTGState *s, int ep, const uint8_t *data,
                   unsigned len, unsigned *taken)
{
    uint32_t ctl = R(s, OTG_DOEPCTL(ep));
    uint32_t tsiz = R(s, OTG_DOEPTSIZ(ep));
    uint32_t xmask = ep ? 0x7ffff : 0x7f;
    uint32_t pmask = ep ? 0x3ff : 0x1;
    uint32_t xfer = tsiz & xmask;
    uint32_t pkts = (tsiz >> 19) & pmask;
    /* DOEPCTL0's size field is read-only and follows DIEPCTL0. */
    unsigned mps = otg_mps(ep ? ctl : R(s, OTG_DIEPCTL(0)), ep);
    bool done = false;

    *taken = 0;
    if (ctl & DEPCTL_STALL) {
        return LINK_STALL;
    }
    if (!(ctl & DEPCTL_EPENA) || (ctl & DEPCTL_NAKSTS) || !pkts || !mps ||
        (R(s, OTG_DCTL) & DCTL_GOUTNAKSTS) ||
        otg_iso_waits(ctl, s->armed_ns[1][ep])) {
        return LINK_NAK;
    }
    do {
        unsigned plen = MIN(mps, len - *taken);
        unsigned store = MIN(plen, xfer);

        otg_dma(R(s, OTG_DOEPDMA(ep)), (uint8_t *)data + *taken, store, true);
        R(s, OTG_DOEPDMA(ep)) += store;
        xfer -= store;
        pkts--;
        *taken += plen;
        if (plen < mps) {
            done = true;
            break;
        }
    } while (pkts && *taken < len);
    if (!pkts) {
        done = true;
    }
    R(s, OTG_DOEPTSIZ(ep)) = (tsiz & ~(xmask | (pmask << 19))) | xfer |
                             (pkts << 19);
    if (done) {
        R(s, OTG_DOEPCTL(ep)) &= ~DEPCTL_EPENA;
        R(s, OTG_DOEPINT(ep)) |= DEPINT_XFERCOMPL;
    }
    return LINK_OK;
}

static void otg_bus_reset(IPodClassicUSBOTGState *s)
{
    R(s, OTG_DSTS) &= ~(DSTS_SUSPSTS | DSTS_ENUMSPD);   /* high speed */
    s->gintsts |= GINTSTS_USBRST | GINTSTS_ENUMDNE;
    s->setup_pending = false;
}

/* The bus goes idle: the host left, or VBUS did. */
static void otg_suspend(IPodClassicUSBOTGState *s)
{
    R(s, OTG_DSTS) |= DSTS_SUSPSTS;
    s->gintsts |= GINTSTS_USBSUSP;
    s->setup_pending = false;
}

static void otg_set_vbus(void *opaque, int n, int level)
{
    IPodClassicUSBOTGState *s = opaque;
    bool on = level != 0;

    if (on == s->vbus) {
        return;
    }
    s->vbus = on;
    if (on) {
        s->gintsts |= GINTSTS_SESSREQINT;
    } else {
        R(s, OTG_GOTGINT) |= GOTGINT_SESENDDET;
        otg_suspend(s);
    }
    otg_update_irq(s);
}

/*
 * The firmware has finished with EP0: EP0 OUT armed, no EP0 interrupt
 * waiting, and the device task back in its wait. Apple's interrupt handler
 * narrows GINTMSK to 0x801c0000 when it hands work to the task (0x08076854)
 * and the task restores the full mask, USBRST included, each time it waits
 * again (0x080fcee0). The handler re-arms EP0 OUT long before the task has
 * finished a transfer, and the task stalls a SETUP that arrives in between.
 */
static bool otg_ep0_idle(IPodClassicUSBOTGState *s)
{
    return (R(s, OTG_DOEPCTL(0)) & DEPCTL_EPENA) && !s->setup_pending &&
           !(R(s, OTG_DOEPINT(0)) & (DEPINT_XFERCOMPL | DOEPINT_SETUP)) &&
           !(R(s, OTG_DIEPINT(0)) & DEPINT_XFERCOMPL) &&
           (R(s, OTG_GINTMSK) & GINTSTS_USBRST);
}

static void otg_link_reply(IPodClassicUSBOTGState *s, int status,
                           const uint8_t *data, unsigned len)
{
    uint8_t head[4] = { status, 0, len & 0xff, len >> 8 };

    qemu_chr_fe_write_all(&s->chr, head, sizeof(head));
    if (len) {
        qemu_chr_fe_write_all(&s->chr, data, len);
    }
}

static void otg_link_request(IPodClassicUSBOTGState *s, uint8_t op, int ep,
                             const uint8_t *data, unsigned len)
{
    static uint8_t buf[4096];
    unsigned n = 0;
    int status = LINK_OK;

    switch (op) {
    case 'Q':
        buf[0] = s->vbus | s->attached << 1 | otg_on_bus(s) << 2 |
                 !!(s->gintsts & GINTSTS_USBRST) << 3 | otg_ep0_idle(s) << 4;
        buf[1] = (R(s, OTG_DCFG) >> 4) & 0x7f;
        n = 2;
        break;
    case 'A':
        s->attached = true;
        break;
    case 'D':
        if (s->attached) {
            s->attached = false;
            otg_suspend(s);
        }
        break;
    case 'R':
        if (!otg_on_bus(s)) {
            status = LINK_NODEV;
        } else {
            otg_bus_reset(s);
        }
        break;
    case 'S':
        if (!otg_on_bus(s)) {
            status = LINK_NODEV;
        } else if (len != 8) {
            status = LINK_STALL;
        } else {
            status = otg_setup(s, data);
        }
        break;
    case 'I':
        if (!otg_on_bus(s)) {
            status = LINK_NODEV;
        } else {
            status = otg_in(s, ep & 0xf, buf, MIN(len, sizeof(buf)), &n);
        }
        break;
    case 'O':
        if (!otg_on_bus(s)) {
            status = LINK_NODEV;
        } else {
            unsigned taken;

            status = otg_out(s, ep & 0xf, data, len, &taken);
            if (status == LINK_OK) {
                buf[0] = taken & 0xff;
                buf[1] = taken >> 8;
                n = 2;
            }
        }
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: unknown host link op 0x%02x\n",
                      TYPE_IPOD_CLASSIC_USB_OTG, op);
        status = LINK_STALL;
        break;
    }
    otg_update_irq(s);
    otg_link_reply(s, status, buf, n);
}

static int otg_link_can_receive(void *opaque)
{
    IPodClassicUSBOTGState *s = opaque;

    return sizeof(s->rx) - s->rx_len;
}

static void otg_link_receive(void *opaque, const uint8_t *buf, int size)
{
    IPodClassicUSBOTGState *s = opaque;

    memcpy(s->rx + s->rx_len, buf, size);
    s->rx_len += size;
    while (s->rx_len >= 4) {
        unsigned len = s->rx[2] | s->rx[3] << 8;
        unsigned payload = s->rx[0] == 'I' ? 0 : len;

        if (payload > sizeof(s->rx) - 4) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: host link frame too long\n",
                          TYPE_IPOD_CLASSIC_USB_OTG);
            s->rx_len = 0;
            otg_link_reply(s, LINK_STALL, NULL, 0);
            return;
        }
        if (s->rx_len < 4 + payload) {
            return;
        }
        otg_link_request(s, s->rx[0], s->rx[1], s->rx + 4, len);
        memmove(s->rx, s->rx + 4 + payload, s->rx_len - 4 - payload);
        s->rx_len -= 4 + payload;
    }
}

static void otg_link_event(void *opaque, QEMUChrEvent event)
{
    IPodClassicUSBOTGState *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        s->rx_len = 0;
        if (s->attached) {
            s->attached = false;
            otg_suspend(s);
            otg_update_irq(s);
        }
    }
}

static bool otg_is_in_ep_reg(hwaddr reg)
{
    return reg >= OTG_DIEPCTL(0) && reg < OTG_DOEPCTL(0);
}

static uint64_t ipod_classic_usb_otg_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    IPodClassicUSBOTGState *s = opaque;
    hwaddr reg = offset & ~3;
    uint32_t v;

    if (offset >= S5L8702_OTG_REGS_SIZE) {
        qemu_log_mask(LOG_UNIMP, "%s: read  (size %d, offset 0x%05"
                      HWADDR_PRIx ")\n", TYPE_IPOD_CLASSIC_USB_OTG, size,
                      offset);
        return 0;
    }
    switch (reg) {
    case OTG_GOTGCTL:
        v = R(s, reg) | GOTGCTL_CONIDSTS;
        if (s->vbus) {
            v |= GOTGCTL_BSESVLD | GOTGCTL_ASESVLD;
        }
        break;
    case OTG_GRSTCTL:
        v = R(s, reg) | GRSTCTL_AHBIDLE;
        break;
    case OTG_GINTSTS:
        v = otg_gintsts(s);
        break;
    case OTG_GSNPSID:
        v = GSNPSID_VALUE;
        break;
    case OTG_GHWCFG1:
        v = GHWCFG1_VALUE;
        break;
    case OTG_GHWCFG2:
        v = GHWCFG2_VALUE;
        break;
    case OTG_GHWCFG3:
        v = GHWCFG3_VALUE;
        break;
    case OTG_GHWCFG4:
        v = GHWCFG4_VALUE;
        break;
    case OTG_HPRT:
        v = otg_on_bus(s) ? HPRT_LINE_J : 0;
        break;
    case OTG_DSTS:
        /* SOFFN, bits 21..8: the microframe count at high speed. */
        v = R(s, reg) |
            (((qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / MICROFRAME_NS) & 0x3fff) << 8);
        break;
    case OTG_DAINT:
        v = otg_daint(s);
        break;
    default:
        v = R(s, reg);
        if (otg_is_in_ep_reg(reg) && (reg & 0x1f) == 0x18) {
            v = FIFO_DEPTH;     /* DTXFSTS: the TX FIFO always has room */
        } else if (otg_is_in_ep_reg(reg) && (reg & 0x1f) == 0x08) {
            v |= DIEPINT_TXFEMP;
        }
        break;
    }
    return v >> ((offset & 3) * 8);
}

static void otg_write_depctl(IPodClassicUSBOTGState *s, hwaddr reg,
                             uint32_t value, bool in, int ep)
{
    uint32_t old = R(s, reg);
    /*
     * Software sets EPENA and the core clears it, on completion or EPDIS. On
     * EP0 the same holds for STALL, which the next SETUP clears. Writing 0
     * to either leaves it as it was: Apple stalls EP0 with DOEPCTL0 =
     * 0x00208000 and expects the SETUP buffer to stay armed.
     */
    uint32_t sticky = DEPCTL_NAKSTS | DEPCTL_EPENA | (ep ? 0 : DEPCTL_STALL);
    uint32_t v = (value & ~(DEPCTL_WRITE_ONLY | DEPCTL_NAKSTS)) |
                 (old & sticky);

    if (value & DEPCTL_SNAK) {
        v |= DEPCTL_NAKSTS;
        if (in) {
            R(s, OTG_DIEPINT(ep)) |= DIEPINT_INEPNAKEFF;
        }
    }
    if (value & DEPCTL_CNAK) {
        v &= ~DEPCTL_NAKSTS;
    }
    if (value & DEPCTL_EPDIS) {
        if (old & DEPCTL_EPENA) {
            R(s, in ? OTG_DIEPINT(ep) : OTG_DOEPINT(ep)) |= DEPINT_EPDISBLD;
        }
        v &= ~DEPCTL_EPENA;
    }
    if (!ep) {
        v |= DEPCTL_USBACTEP;   /* EP0 is always active */
    }
    if (value & DEPCTL_EPENA) {
        s->armed_ns[!in][ep] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    R(s, reg) = v;
    if (!in && !ep && (v & DEPCTL_EPENA) && s->setup_pending) {
        otg_deliver_setup(s);
    }
}

static void otg_soft_reset(IPodClassicUSBOTGState *s)
{
    s->gintsts = 0;
    R(s, OTG_GOTGINT) = 0;
    for (int n = 0; n < S5L8702_OTG_EPS; n++) {
        R(s, OTG_DIEPCTL(n)) &= ~DEPCTL_EPENA;
        R(s, OTG_DOEPCTL(n)) &= ~DEPCTL_EPENA;
        R(s, OTG_DIEPINT(n)) = 0;
        R(s, OTG_DOEPINT(n)) = 0;
    }
    s->setup_pending = false;
}

static void ipod_classic_usb_otg_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    IPodClassicUSBOTGState *s = opaque;
    hwaddr reg = offset & ~3;
    uint32_t v = value;

    if (offset >= S5L8702_OTG_REGS_SIZE) {
        qemu_log_mask(LOG_UNIMP, "%s: write (size %d, offset 0x%05"
                      HWADDR_PRIx ", value 0x%08" PRIx64 ")\n",
                      TYPE_IPOD_CLASSIC_USB_OTG, size, offset, value);
        return;
    }
    if (size < 4) {
        unsigned shift = (offset & 3) * 8;
        uint32_t mask = (uint32_t)((1ull << (size * 8)) - 1) << shift;
        bool w1c = reg == OTG_GOTGINT || reg == OTG_GINTSTS ||
                   (reg >= OTG_DIEPCTL(0) && reg < OTG_DOEPCTL(S5L8702_OTG_EPS) &&
                    (reg & 0x1f) == 0x08);

        /* Lanes left out of a write-1-to-clear write clear nothing. */
        v = ((v << shift) & mask) | (w1c ? 0 : R(s, reg) & ~mask);
    }

    switch (reg) {
    case OTG_GOTGINT:
        R(s, reg) &= ~v;
        break;
    case OTG_GRSTCTL:
        if (v & GRSTCTL_CSRST) {
            otg_soft_reset(s);
        }
        /* Resets and FIFO flushes finish at once. */
        R(s, reg) = v & ~(GRSTCTL_CSRST | GRSTCTL_RXFFLSH | GRSTCTL_TXFFLSH |
                          GRSTCTL_AHBIDLE);
        break;
    case OTG_GINTSTS:
        s->gintsts &= ~(v & GINTSTS_LATCHED);
        break;
    case OTG_GSNPSID:
    case OTG_GHWCFG1:
    case OTG_GHWCFG2:
    case OTG_GHWCFG3:
    case OTG_GHWCFG4:
    case OTG_HPRT:
    case OTG_DSTS:
    case OTG_DAINT:
        break;          /* read-only */
    case OTG_DCTL: {
        uint32_t d = (v & ~(DCTL_WRITE_ONLY | DCTL_STATUS)) |
                     (R(s, reg) & DCTL_STATUS);

        if (v & DCTL_SGNPINNAK) {
            d |= DCTL_GNPINNAKSTS;
        }
        if (v & DCTL_CGNPINNAK) {
            d &= ~DCTL_GNPINNAKSTS;
        }
        if (v & DCTL_SGOUTNAK) {
            d |= DCTL_GOUTNAKSTS;
        }
        if (v & DCTL_CGOUTNAK) {
            d &= ~DCTL_GOUTNAKSTS;
        }
        R(s, reg) = d;
        break;
    }
    default:
        if (reg >= OTG_DIEPCTL(0) && reg < OTG_DOEPCTL(S5L8702_OTG_EPS)) {
            bool in = otg_is_in_ep_reg(reg);
            int ep = ((reg - OTG_DIEPCTL(0)) & 0x1ff) / 0x20;

            switch (reg & 0x1f) {
            case 0x00:
                otg_write_depctl(s, reg, v, in, ep);
                break;
            case 0x08:
                R(s, reg) &= ~v;
                break;
            case 0x18:
                break;          /* DTXFSTS is read-only */
            default:
                R(s, reg) = v;
                break;
            }
        } else {
            R(s, reg) = v;
        }
        break;
    }
    otg_update_irq(s);
}

static const MemoryRegionOps ipod_classic_usb_otg_ops = {
    .read = ipod_classic_usb_otg_read,
    .write = ipod_classic_usb_otg_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void ipod_classic_usb_otg_reset(DeviceState *dev)
{
    IPodClassicUSBOTGState *s = IPOD_CLASSIC_USB_OTG(dev);

    memset(s->reg, 0, sizeof(s->reg));
    s->gintsts = 0;
    s->setup_pending = false;
    R(s, OTG_DCTL) = DCTL_SDIS;
    R(s, OTG_DSTS) = DSTS_SUSPSTS;
    /* The FIFO sizes come up at their largest; the firmware only shrinks them. */
    R(s, OTG_GRXFSIZ) = FIFO_DEPTH;
    R(s, OTG_GNPTXFSIZ) = FIFO_DEPTH << 16 | FIFO_DEPTH;
    for (int n = 1; n < S5L8702_OTG_EPS; n++) {
        R(s, OTG_DIEPTXF(n)) = FIFO_DEPTH << 16 | FIFO_DEPTH;
    }
    otg_update_irq(s);
}

static void ipod_classic_usb_otg_realize(DeviceState *dev, Error **errp)
{
    IPodClassicUSBOTGState *s = IPOD_CLASSIC_USB_OTG(dev);

    qemu_chr_fe_set_handlers(&s->chr, otg_link_can_receive, otg_link_receive,
                             otg_link_event, NULL, s, NULL, true);
}

static void ipod_classic_usb_otg_init(Object *obj)
{
    IPodClassicUSBOTGState *s = IPOD_CLASSIC_USB_OTG(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &ipod_classic_usb_otg_ops, s,
                          TYPE_IPOD_CLASSIC_USB_OTG, S5L8702_OTG_MEM_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in_named(DEVICE(obj), otg_set_vbus, "vbus", 1);
}

static Property ipod_classic_usb_otg_properties[] = {
    DEFINE_PROP_CHR("chardev", IPodClassicUSBOTGState, chr),
    DEFINE_PROP_END_OF_LIST(),
};

static const VMStateDescription vmstate_ipod_classic_usb_otg = {
    .name = TYPE_IPOD_CLASSIC_USB_OTG,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, IPodClassicUSBOTGState,
                             S5L8702_OTG_REGS_SIZE / 4),
        VMSTATE_UINT32(gintsts, IPodClassicUSBOTGState),
        VMSTATE_BOOL(vbus, IPodClassicUSBOTGState),
        VMSTATE_BOOL(attached, IPodClassicUSBOTGState),
        VMSTATE_BOOL(setup_pending, IPodClassicUSBOTGState),
        VMSTATE_UINT8_ARRAY(setup, IPodClassicUSBOTGState, 8),
        VMSTATE_END_OF_LIST()
    }
};

static void ipod_classic_usb_otg_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ipod_classic_usb_otg_realize;
    dc->reset = ipod_classic_usb_otg_reset;
    dc->vmsd = &vmstate_ipod_classic_usb_otg;
    dc->desc = "S5L8702 USB OTG core (Synopsys DWC2, device mode)";
    device_class_set_props(dc, ipod_classic_usb_otg_properties);
}

static const TypeInfo ipod_classic_usb_otg_info = {
    .name          = TYPE_IPOD_CLASSIC_USB_OTG,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicUSBOTGState),
    .instance_init = ipod_classic_usb_otg_init,
    .class_init    = ipod_classic_usb_otg_class_init,
};

static void ipod_classic_usb_otg_register_types(void)
{
    type_register_static(&ipod_classic_usb_otg_info);
}

type_init(ipod_classic_usb_otg_register_types)
