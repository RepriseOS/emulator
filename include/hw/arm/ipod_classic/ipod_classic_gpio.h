/*
 * S5L8702 GPIO, 0x3CF00000 (GPIO_BASE).
 *
 * Sixteen groups of eight pins, 0x20 bytes of registers each. Layout from
 * Rockbox, firmware/export/s5l87xx.h:1370-1384 (the GPIO_OFFSET_BITS==5 arm,
 * which is the S5L8702):
 *
 *   +0x00 PCON(i)   pin configuration, four bits per pin
 *   +0x04 PDAT(i)   pin data
 *   +0x08 PUNA(i)
 *   +0x0C PUNB(i)
 *   +0x10 PUNC(i)
 *
 * Pin n lives in group n>>3 at bit n&7. Apple's accessor is 0x08325584:
 *
 *   r2 = [GPIO_BASE + ((pin >> 3) << 5) + 4]   ; PDAT(pin >> 3)
 *   *out = (r2 >> (pin & 7)) & 1
 *
 * WHY THIS DEVICE EXISTS, and it is one bit:
 *
 * 0x080aeca4 is gpio_get_pin(86) and nothing else. 0x08328720 -- the body of
 * the RTXC task that owns storage arrival -- calls it as the last of four
 * guards and posts message type 0 ("mount") to queue 4 when it is 1, or type 1
 * ("no media") when it is 0:
 *
 *   bl 0x08294d7c ; cmp r0,#0 ; bne no_media     (PMU register 0x4b bit 2)
 *   bl 0x08295508 ; cmp r0,#0 ; bne no_media     (PMU 0x12/0x4b)
 *   bl 0x080a1474 ; cmp r0,#0 ; bne no_media     ([0x089120a1] != 100)
 *   bl 0x080aeca4 ; cmp r0,#0 ; movne r1,#0      <- gpio_get_pin(86)
 *   mov r0,#4 ; bl 0x080b2ce8                    ; post {r1} to queue 4
 *
 * MEASURED with a disk attached: the first three guards return 0 and the
 * fourth returned 0 as well, because GPIO was create_unimplemented_device() and
 * read as zero. So the guard chain posted "no media" when a disk was in fact
 * attached, which is plainly wrong and is what this device fixes. MEASURED
 * after the fix: GPIOTRACE shows PDAT(10) -> 0x40, i.e. pin 86 reads 1, and the
 * message becomes type 0.
 *
 * NECESSARY, NOT SUFFICIENT, and the earlier version of this note overstated
 * it. Fixing the pin does NOT make a boot with a disk draw: 0x080b2ce8
 * dispatches the announcement through [0x08911ad8], which is still 0 at 45 s
 * (measured through the monitor, "xp /1wx 0x08911ad8"), so the message is
 * dropped. The boot still parks in "while (!ready) wait();" at 0x081228c4 and
 * still screendumps 0 lit pixels.
 *
 * Pin 86 is the headphone jack's detect line, high while something is in it:
 * 2.0.5's TopPlugTask installs an EIC interrupt on it (0x081e427c, 0x08130718)
 * and HPhoneDetTask (0x08389e8c) announces its changes. The model keeps it high
 * whenever a drive is attached and the jack is not empty, and pulls it low for
 * a moment when a headset replaces headphones or the other way round. The jack
 * is occupied at start-up. With no -drive the pin reads 0
 * and the machine behaves exactly as it did before this device existed.
 *
 * Every pin but 86 and 89 reads 0, which is also exactly what the
 * unimplemented device did. Two are worth naming because the firmware reads
 * them:
 *
 *   pins 52,53 -> PDAT(6) bits 4,5, read by 0x0807ff94 (lcd_get_type). Zero
 *                 selects panel type 0, whose driver record is 0x08911fe0 and
 *                 whose command set is the 8-bit one -- consistent with the
 *                 LCD_CON = 0x80000c21 the guest actually writes. Leave at 0.
 *   PDAT(11)   -> read 2130 times in 30 s with no disk but only 8 times in 30 s
 *                 with one (measured with GPIOTRACE=1; the diskless figure is
 *                 inflated by the reboot cycle, which repeats the probe on
 *                 every attempt). Bit 1 is pin 89, below.
 *
 * Pin 89, PDAT(11) bit 1, is the board strap for the disk: high for a CE-ATA
 * drive on SDCI, low for one on the ATA bus. Firmware 2.0.5 reads it in
 * 0x082b2eb0, Rockbox in ata_init() ("ceata = PDAT(11) & BIT(1)",
 * storage_ata-6g.c). The "ce-ata" property sets it.
 *
 * GPIOCMD, +0x200, configures one pin: (group << 16) | (pin << 8) | function,
 * the function being the same four-bit code PCON holds (0xe/0xf drive the pin
 * low/high as an output). Rockbox writes it in that form (gpio-s5l8702.c,
 * "GPIOCMD = 0xe0700" makes pin E7 an input; power-6g.c, "0xb070e | level"),
 * and Apple's 0x08361fe4 composes the same word. The model folds it into
 * PCON; output levels are still not modelled.
 *
 * THE CLICK WHEEL LINES, pins E2 and E4 (group 14, pins 2 and 4). Rockbox's
 * s5l_clickwheel_init() puts E2..E5 in function 2 ("PCON14 = ... 0x00222200")
 * and, when the hold switch locks, parks E2 and E4 as outputs and stops the
 * wheel controller ("PCON14 = ... 0x000e0e00", button-clickwheel.c). Apple's
 * hold handler 0x080559dc does the same through GPIOCMD (0x000e040e and
 * 0x000e020e to lock, 0x000e0202 and 0x000e0402 to unlock), and its standby
 * path parks the same two pins. The "wheel-lines" output is high while both
 * are in function 2; the click wheel model takes no input while it is low.
 *
 * Based on Rockbox's firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart
 * van Adrichem; firmware/target/arm/s5l8702/gpio-s5l8702.c by Cástor Muñoz;
 * firmware/target/arm/s5l8702/ipod6g/storage_ata-6g.c by Dave Chapman and
 * Michael Sparmann.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_IPOD_CLASSIC_GPIO_H
#define HW_ARM_IPOD_CLASSIC_GPIO_H

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_IPOD_CLASSIC_GPIO "s5l8702.gpio"
OBJECT_DECLARE_SIMPLE_TYPE(IPodClassicGPIOState, IPOD_CLASSIC_GPIO)

#define S5L8702_GPIO_MEM_SIZE   0x1000
#define S5L8702_GPIO_GROUPS     16
#define S5L8702_GPIO_STRIDE     0x20

#define S5L8702_GPIO_PCON       0x00
#define S5L8702_GPIO_PDAT       0x04
#define S5L8702_GPIO_PUNA       0x08
#define S5L8702_GPIO_PUNB       0x0C
#define S5L8702_GPIO_PUNC       0x10
#define S5L8702_GPIO_CMD        0x200

#define S5L8702_GPIO_FUNC_WHEEL 2
#define S5L8702_GPIO_FUNC_LOW   0xe             /* output, driven low */
#define S5L8702_GPIO_FLASH_CS   0
#define S5L8702_GPIO_WHEEL_A    (14 * 8 + 2)    /* E2 */
#define S5L8702_GPIO_WHEEL_B    (14 * 8 + 4)    /* E4 */

/* Headphone detect and the disk's bus. See the notes above. */
#define S5L8702_GPIO_PIN_MEDIA  86
#define S5L8702_GPIO_PIN_CE_ATA 89

struct IPodClassicGPIOState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;

    uint32_t pcon[S5L8702_GPIO_GROUPS];
    uint32_t puna[S5L8702_GPIO_GROUPS];
    uint32_t punb[S5L8702_GPIO_GROUPS];
    uint32_t punc[S5L8702_GPIO_GROUPS];
    /* What the pins read as. Inputs only; see the note on writes in the .c. */
    uint32_t pdat[S5L8702_GPIO_GROUPS];

    /* Property: drives pin 86. Set by the machine from drive_get(IF_IDE). */
    bool media_present;
    /* Property: drives pin 89. */
    bool ce_ata;

    /* High while E2 and E4 are click wheel lines; see the note above. */
    qemu_irq wheel_lines;
    /* Pin 86 again, for the EIC. */
    qemu_irq jack;
    /* Chip select of the boot flash, active low. */
    qemu_irq flash_cs;
    QEMUTimer *jack_timer;
    /* Nothing is in the jack. Survives a reset: nobody touched the plug. */
    bool jack_empty;
};

/*
 * Something goes into the headphone jack. In place of another plug, pin 86
 * drops for a moment; into an empty jack, it rises at once.
 */
void ipod_classic_gpio_replug_jack(IPodClassicGPIOState *s);
/* The plug comes out and the jack stays empty. */
void ipod_classic_gpio_empty_jack(IPodClassicGPIOState *s);

#endif /* HW_ARM_IPOD_CLASSIC_GPIO_H */
