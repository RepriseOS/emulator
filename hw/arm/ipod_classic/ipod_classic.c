/*
 * Apple iPod classic (6th generation), Samsung S5L8702 SoC.
 *
 * Milestone H1: CPU, RAM and the interrupt controllers, plus a -kernel style
 * boot path so a raw image (a Rockbox build, for now) can be dropped straight
 * into SDRAM without going through a bootrom we do not have. Every peripheral
 * that is not modelled yet is registered as an unimplemented device so that
 * -d unimp tells us exactly what the guest reaches for next.
 *
 * See docs/ipod/classic-hardware.md for the memory map and what is modelled.
 *
 * Based on Rockbox's firmware/export/s5l87xx.h by Marcoen Hirschberg and Bart
 * van Adrichem; firmware/target/arm/s5l8702/dma-s5l8702.h by Cástor Muñoz;
 * firmware/target/arm/s5l8702/crt0.S by Marcoen Hirschberg and Denes
 * Balatoni; firmware/target/arm/s5l8702/clocking-s5l8702.c by Cástor Muñoz.
 * The start from the boot flash is based on its norboot-target.h and
 * crypto-s5l8702.h in the same directory by Michael Sparmann, and
 * bootloader/ipod-s5l87xx.c, Copyright (C) 2005 by Dave Chapman.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/arm/boot.h"
#include "hw/loader.h"
#include "elf.h"
#include "exec/address-spaces.h"
#include "hw/misc/unimp.h"
#include "hw/qdev-properties.h"
#include "sysemu/block-backend.h"
#include "sysemu/blockdev.h"
#include "hw/irq.h"
#include "sysemu/sysemu.h"
#include "sysemu/reset.h"
#include "sysemu/cpu-timers.h"
#include "sysemu/replay.h"
#include "exec/tb-flush.h"
#include "qemu/host-utils.h"
#include "hw/qdev-clock.h"
#include "hw/dma/pl080.h"
#include "hw/arm/ipod_classic/ipod_classic.h"
#include "hw/arm/ipod_classic/ipod_classic_clk.h"
#include "hw/arm/ipod_classic/ipod_classic_audioin.h"
#include "hw/arm/ipod_classic/ipod_classic_cs42l55.h"
#include "hw/arm/ipod_classic/ipod_classic_hle_audio.h"
#include "hw/arm/ipod_classic/ipod_classic_hle_np.h"
#include "hw/arm/ipod_classic/ipod_classic_np_overlay.h"
#include "hw/arm/ipod_classic/ipod_classic_sha1.h"
#include "hw/arm/ipod_classic/ipod_classic_timer.h"
#include "hw/sysbus.h"
#include "target/arm/cpregs.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "semihosting/semihost.h"
#include "chardev/char.h"
#include "hw/qdev-properties-system.h"
#include "hw/arm/ipod_classic/ipod_classic_usb_otg.h"
#include "hw/arm/ipod_classic/ipod_classic_usb_phy.h"

static MemoryRegion *allocate_ram(MemoryRegion *top, const char *name,
                                  uint32_t addr, uint32_t size)
{
    MemoryRegion *sec = g_new(MemoryRegion, 1);
    memory_region_init_ram(sec, NULL, name, size, &error_fatal);
    memory_region_add_subregion(top, addr, sec);
    return sec;
}

static void ipod_classic_cpu_setup(MachineState *machine, MemoryRegion **sysmem,
                                   ARMCPU **cpu, AddressSpace **nsas)
{
    Object *cpuobj = object_new(machine->cpu_type);
    *cpu = ARM_CPU(cpuobj);
    CPUState *cs = CPU(*cpu);

    *sysmem = get_system_memory();

    object_property_set_link(cpuobj, "memory", OBJECT(*sysmem), &error_abort);
    object_property_set_bool(cpuobj, "realized", true, &error_fatal);

    *nsas = cpu_get_address_space(cs, ARMASIdx_NS);

    object_unref(cpuobj);
}

/*
 * Reproduce what the bootrom leaves in the top of IRAM1 before it jumps into
 * the OS image. See the S5L8702_SYSINFO_* comments in the machine header for
 * the disassembly each field comes from.
 *
 * Written on every reset, not just at startup, because it lives in RAM the
 * guest is free to overwrite and because a guest-requested reboot (SWRCON)
 * has to come back to a machine that looks freshly powered on.
 */
static void ipod_classic_write_bootinfo(IPodClassicMachineState *nms)
{
    uint32_t sysinfo[S5L8702_SYSINFO_SIZE / 4] = {
        [S5L8702_SYSINFO_HW_ID_OFF / 4]      = cpu_to_le32(S5L8702_HW_ID),
        [S5L8702_SYSINFO_DRAM_SIZE_OFF / 4]  = cpu_to_le32(SDRAM_MEM_SIZE),
        [S5L8702_SYSINFO_DRAM_BASE_OFF / 4]  = cpu_to_le32(SDRAM_MEM_BASE),
        [S5L8702_SYSINFO_IRAM_SIZE_OFF / 4]  =
            cpu_to_le32(IRAM0_MEM_SIZE + IRAM1_MEM_SIZE),
        [S5L8702_SYSINFO_CODEC_OFF / 4]      = cpu_to_le32(S5L8702_CODEC_ID),
        [S5L8702_SYSINFO_LOADER_VER_OFF / 4] = cpu_to_le32(S5L8702_LOADER_VERSION),
    };
    uint32_t tag = cpu_to_le32(S5L8702_SYSINFO_MAGIC);
    uint32_t ptr = cpu_to_le32(S5L8702_SYSINFO_BASE);
    uint8_t zero[0x100] = { 0 };

    cpu_physical_memory_write(S5L8702_BOOTINFO_BASE, zero, sizeof(zero));
    if (nms->sysinfo_path[0] != '\0') {
        /* A block taken from a real device replaces the synthesised one. */
        uint8_t *data = NULL;
        gsize size;

        if (!g_file_get_contents(nms->sysinfo_path, (char **)&data, &size,
                                 NULL) || size != S5L8702_SYSINFO_SIZE) {
            error_report("sysinfo \"%s\" must be readable and exactly 0x%x "
                         "bytes", nms->sysinfo_path, S5L8702_SYSINFO_SIZE);
            exit(1);
        }
        cpu_physical_memory_write(S5L8702_SYSINFO_BASE, data, size);
        g_free(data);
    } else {
        cpu_physical_memory_write(S5L8702_SYSINFO_BASE, sysinfo,
                                  sizeof(sysinfo));
    }
    cpu_physical_memory_write(S5L8702_BOOTINFO_TAG, &tag, sizeof(tag));
    cpu_physical_memory_write(S5L8702_BOOTINFO_PTR, &ptr, sizeof(ptr));
}

/*
 * Stand in for the boot ROM: copy the first program from the boot flash to
 * IRAM0 and start it there. The boot ROM checks the image's signature and
 * decrypts it with a key fused into the chip; the model takes it as it is, so
 * it has to be plaintext.
 */
static void ipod_classic_load_norboot(IPodClassicMachineState *nms)
{
    uint8_t header[S5L8702_IM3_HEADER];
    g_autofree uint8_t *body = NULL;
    uint32_t size, entry;

    if (blk_pread(nms->boot_flash, S5L8702_NORBOOT_OFFSET, sizeof(header),
                  header, 0) < 0) {
        error_report("could not read the boot flash");
        exit(1);
    }
    entry = ldl_le_p(header + S5L8702_IM3_ENTRY);
    size = ldl_le_p(header + S5L8702_IM3_SIZE);
    if (memcmp(header, "87021.0", 7) || !size || size > IRAM0_MEM_SIZE ||
        entry >= size) {
        error_report("the boot flash has no program at 0x%x",
                     S5L8702_NORBOOT_OFFSET);
        exit(1);
    }
    if (header[S5L8702_IM3_TYPE] != S5L8702_IM3_PLAIN) {
        error_report("the program in the boot flash is encrypted");
        exit(1);
    }
    body = g_malloc(size);
    if (blk_pread(nms->boot_flash, S5L8702_NORBOOT_OFFSET + sizeof(header),
                  size, body, 0) < 0) {
        error_report("could not read the boot flash");
        exit(1);
    }
    cpu_physical_memory_write(IRAM0_MEM_BASE, body, size);
    /*
     * The boot ROM leaves the header at the start of IRAM1. Rockbox's bootloader
     * finds Apple's loader behind itself with the size in it (launch_onb in
     * bootloader/ipod-s5l87xx.c).
     */
    cpu_physical_memory_write(IRAM1_MEM_BASE, header, sizeof(header));
    nms->reset_pc = IRAM0_MEM_BASE + entry;
}

/*
 * The part of the boot ROM that Apple's boot loader calls. Before the loader
 * starts an OS image it hands the image to the ROM, through a table of function
 * pointers.
 *
 * Written from the calls in the loader's ROM module: a function returns non-zero
 * for an image it accepts, and the loader waits for the AES engine after it.
 * This one accepts a plaintext image. The keys for the others are inside the
 * chip.
 *
 * The other entries start the recovery mode over USB, or save and restore
 * interrupt handlers around that. They do nothing here and return 0.
 */
static void ipod_classic_add_rom_table(MemoryRegion *sysmem)
{
    enum { NOTHING = 0x100, PREPARE = 0x110, SIZE = 0x1000 };
    static const uint32_t nothing[] = {
        0xe3a00000,     /* mov r0, #0 */
        0xe12fff1e,     /* bx lr */
    };
    static const uint32_t prepare[] = {
        0xe5d00007,     /* ldrb r0, [r0, #S5L8702_IM3_TYPE] */
        0xe3500002,     /* cmp r0, #S5L8702_IM3_PLAIN */
        0x03a00001,     /* moveq r0, #1 */
        0x13a00000,     /* movne r0, #0 */
        0xe12fff1e,     /* bx lr */
    };
    MemoryRegion *rom = g_new(MemoryRegion, 1);
    uint8_t *data;

    memory_region_init_rom(rom, NULL, "bootrom-table", SIZE, &error_fatal);
    data = memory_region_get_ram_ptr(rom);
    for (unsigned i = 0; i < ARRAY_SIZE(nothing); i++) {
        stl_le_p(data + NOTHING + i * 4, nothing[i]);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(prepare); i++) {
        stl_le_p(data + PREPARE + i * 4, prepare[i]);
    }
    for (unsigned i = 0; i < S5L8702_ROM_TABLE_END; i += 4) {
        uint32_t value = S5L8702_ROM_BASE + NOTHING;

        if (i == S5L8702_ROM_TABLE_CONTEXT) {
            /* Where the ROM keeps the pointer to its working memory. */
            value = S5L8702_ROM_CONTEXT_PTR;
        } else if (i == S5L8702_ROM_TABLE_PREPARE) {
            value = S5L8702_ROM_BASE + PREPARE;
        }
        stl_le_p(data + S5L8702_ROM_TABLE + i, value);
    }
    memory_region_add_subregion(sysmem, S5L8702_ROM_BASE, rom);
}

static void ipod_classic_cpu_reset(void *opaque)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE((MachineState *)opaque);
    CPUState *cs = CPU(nms->cpu);

    cpu_reset(cs);
    if (nms->boot_flash) {
        /*
         * The loader fills in the boot parameters. A restart keeps them: the
         * OS leaves the name of the image it wants in there.
         */
        ipod_classic_load_norboot(nms);
        cpu_set_pc(cs, nms->reset_pc);
        return;
    }
    cpu_set_pc(cs, nms->reset_pc);
    ipod_classic_write_bootinfo(nms);
}

/*
 * The scratch stack the -kernel hand-off seeds: the top of IRAM0. crt0.S's
 * memory_init() runs on it for a handful of pushes and the app switches to its
 * own stacks the moment it returns, so nothing lives here for long. IRAM0's top
 * keeps it clear of the SYSINFO block, which sits at the top of IRAM1.
 */
#define S5L8702_HANDOFF_SP   (IRAM0_MEM_BASE + IRAM0_MEM_SIZE)

static void ipod_classic_poke32(hwaddr addr, uint32_t value)
{
    uint32_t le = cpu_to_le32(value);
    cpu_physical_memory_write(addr, &le, sizeof(le));
}

/*
 * Reproduce the state the bootrom + Rockbox/emCORE bootloader leave behind when
 * they hand control to a raw OS image, for the -kernel path that skips them.
 * Two things the firmware relies on that a cold ARM reset does not provide:
 *
 *  - A valid stack pointer. Rockbox's crt0.S (non-BOOTLOADER) calls
 *    memory_init() -- whose first instruction is "push {r4,lr}" -- BEFORE it
 *    sets up its own stacks (firmware/target/arm/s5l8702/crt0.S:143 vs :184), so
 *    it runs on whatever SP the bootloader left in SVC mode. With SP=0 from
 *    reset that push writes to 0xfffffff8 and takes an unhandled data abort into
 *    a still-zero vector table -- MEASURED: pc then walks 0x10,0x14,... The
 *    retailOS is unaffected because it sets its own SP before pushing anything
 *    (it boots today with SP=0, which would fault the same way if it did not).
 *
 *  - A running microsecond timer. USEC_TIMER == TECNT of timer E, and udelay()
 *    spins on it with no timeout (system-target.h). The only thing that starts
 *    timer E is usec_timer_init(), which is #ifdef BOOTLOADER
 *    (clocking-s5l8702.c:381), so the app never starts it and the first I2C
 *    transfer in pmu_preinit() -- udelay(5) -- would hang. We program timer E
 *    exactly as usec_timer_init() does: source ECLK/1, prescaler 11 so
 *    12 MHz / 12 = 1 MHz, DATA0 = ~0, free-running, CLR|EN. The retailOS drives
 *    timer E at 1 MHz itself and re-programs it (with CLR) before use, so this
 *    is transparent to it -- confirmed by navtest.sh.
 *
 * Skipped when a real bootrom is supplied: the chain would then do this itself.
 * Done from the machine reset AFTER qemu_devices_reset() so the timer device's
 * own reset does not undo the timer program -- see ipod_classic_machine_reset().
 */
static void ipod_classic_handoff(IPodClassicMachineState *nms)
{
    if (nms->bootrom_path[0] != '\0' || nms->boot_flash) {
        return;
    }

    /* The SVC-mode stack the bootloader would have left in r13. */
    nms->cpu->env.regs[13] = S5L8702_HANDOFF_SP;

    /* Timer E at 1 MHz, the register-for-register image of usec_timer_init(). */
    ipod_classic_poke32(TIMER_MEM_BASE + 0xA0, (4u << 8) | (1u << 6)); /* TECON  */
    ipod_classic_poke32(TIMER_MEM_BASE + 0xB0, (12000000u / 1000000u) - 1u);
                                                                      /* TEPRE  */
    ipod_classic_poke32(TIMER_MEM_BASE + 0xA8, 0xffffffffu);          /* TEDATA0 */
    ipod_classic_poke32(TIMER_MEM_BASE + 0xA4, (1u << 1) | (1u << 0));/* TECMD  */
}

static void ipod_classic_machine_reset(MachineState *machine,
                                       ShutdownCause reason)
{
    /*
     * Reset every device the normal way first -- that includes the timer's own
     * reset -- and only THEN reproduce the bootloader hand-off, so the timer we
     * program does not get wiped a moment later. The sysbus cold-reset handler
     * is registered by qdev_machine_creation_done(), i.e. after this machine's
     * init has registered ipod_classic_cpu_reset(), so it would otherwise run
     * last. This override is the one place guaranteed to run after all of them.
     */
    qemu_devices_reset(reason);
    ipod_classic_handoff(IPOD_CLASSIC_MACHINE(machine));
}

static void ipod_classic_memory_setup(MachineState *machine,
                                      MemoryRegion *sysmem, AddressSpace *nsas)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(machine);

    MemoryRegion *iram0;
    MemoryRegion *sdram;
    MemoryRegion *sdram_uncached;

    sdram = allocate_ram(sysmem, "sdram", SDRAM_MEM_BASE, SDRAM_MEM_SIZE);

    /*
     * DRAM ALSO ANSWERS AT 0x88000000, and this is not decoration.
     *
     * The SoC exposes the same DRAM twice, cached low and uncached with bit 31
     * set, and the firmware uses both at once: the note on DMAC0 below already
     * says the guest programs a channel with the cached alias (0x0be55320)
     * while the CPU runs on the uncached one (0x8be55320).
     *
     * MEASURED with SHA1TRACE=1: the SHA-1 engine is handed 0x8ba718c0 and
     * 0x8ba7192c, which are 0x88000000 + 0x03a718c0 and + 0x03a7192c -- offsets
     * comfortably inside 64 MB, i.e. the uncached view of 0x0ba718c0. With
     * nothing mapped there, cpu_physical_memory_read returned ZEROS and the
     * engine hashed nothing at all. Any digest the firmware compared against
     * was therefore guaranteed to mismatch, which is what emptied the music
     * library the moment the accelerator was wired up.
     */
    sdram_uncached = g_new(MemoryRegion, 1);
    memory_region_init_alias(sdram_uncached, NULL, "sdram-uncached", sdram, 0,
                             SDRAM_MEM_SIZE);
    memory_region_add_subregion(sysmem, SDRAM_UNCACHED_MEM_BASE,
                                sdram_uncached);

    iram0 = allocate_ram(sysmem, "iram0", IRAM0_MEM_BASE, IRAM0_MEM_SIZE);
    allocate_ram(sysmem, "iram1", IRAM1_MEM_BASE, IRAM1_MEM_SIZE);

    /*
     * IRAMSPILL=N: RAM immediately above IRAM1, for MEASUREMENT ONLY.
     *
     * The render's halfword copy at 0x08016f08 walks its destination straight
     * off the top of IRAM1 -- caught at the data-abort vector with
     * r2 = 0x22040a16, i.e. 0xa16 past the end -- and that single abort is what
     * becomes CPU_exception_handler and the software reset that cuts playback
     * short. Whether the ring it is filling is bigger than 128 KB on real
     * hardware, or the pointer should have wrapped and did not, is UNDETERMINED.
     * Backing the region lets the run continue so the overrun can be measured:
     * where the writes actually stop says how big the firmware believes the ring
     * is. It is not a fix and must not be left on.
     */
    if (getenv("IRAMSPILL")) {
        unsigned long n = strtoul(getenv("IRAMSPILL"), NULL, 0);
        if (n) {
            allocate_ram(sysmem, "iram-spill",
                         IRAM1_MEM_BASE + IRAM1_MEM_SIZE, (uint32_t)n);
            fprintf(stderr, "IRAMSPILL: %lu bytes mapped above IRAM1 "
                            "(measurement aid, not a fix)\n", n);
        }
    }

    nms->reset_pc = SDRAM_MEM_BASE;

    /*
     * IRAM0 also appears at address 0, which is where the ARM926 takes its
     * exceptions from. Rockbox's crt0.S is explicit about it -- "copy vector
     * section to start of IRAM0 (it will be mapped to 0x0)" and "we do not
     * want to execute from 0x0 as iram will be mapped there".
     *
     * What we do not know yet is whether the bootrom sits there first and the
     * alias only appears after a remap, the way the S5L8720 works. Until a
     * bootrom dump settles it, a supplied bootrom takes the address instead.
     */
    if (nms->bootrom_path[0] == '\0') {
        MemoryRegion *alias = g_new(MemoryRegion, 1);
        memory_region_init_alias(alias, NULL, "iram0-alias", iram0, 0,
                                 IRAM0_MEM_SIZE);
        memory_region_add_subregion(sysmem, 0, alias);
    }

    if (nms->boot_flash) {
        ipod_classic_add_rom_table(sysmem);
    }

    if (nms->bootrom_path[0] != '\0') {
        uint8_t *data = NULL;
        gsize size;

        if (!g_file_get_contents(nms->bootrom_path, (char **)&data, &size,
                                 NULL)) {
            error_report("could not read bootrom \"%s\"", nms->bootrom_path);
            exit(1);
        }
        if (size > BOOTROM_MEM_SIZE) {
            error_report("bootrom is 0x%zx bytes, the window at 0x%x is only "
                         "0x%x", (size_t)size, (unsigned)BOOTROM_MEM_BASE,
                         (unsigned)BOOTROM_MEM_SIZE);
            exit(1);
        }
        allocate_ram(sysmem, "bootrom", BOOTROM_MEM_BASE, BOOTROM_MEM_SIZE);
        address_space_rw(nsas, BOOTROM_MEM_BASE, MEMTXATTRS_UNSPECIFIED, data,
                         size, 1);
        g_free(data);
        nms->reset_pc = BOOTROM_MEM_BASE;
    }

    /*
     * -kernel takes either an ELF or a raw binary, and wins over the bootrom
     * so an image can be booted directly while a bootrom is still supplied for
     * whatever it may map.
     *
     * An ELF carries its own load addresses and entry point, which matters
     * because the two things we want to boot land in different places: a
     * Rockbox bootloader runs from IRAM1 at 0x22020800, while the osos image
     * of a retail firmware loads at 0x08000000 (addr in the firmware
     * directory, see docs/ipod/firmware.md). A raw binary has no such
     * information, so it goes to SDRAM.
     */
    if (machine->kernel_filename) {
        uint64_t entry = 0, lowaddr = 0, highaddr = 0;
        ssize_t size;

        size = load_elf(machine->kernel_filename, NULL, NULL, NULL, &entry,
                        &lowaddr, &highaddr, NULL, 0, EM_ARM, 1, 0);
        if (size > 0) {
            info_report("loaded ELF \"%s\": 0x%" PRIx64 "-0x%" PRIx64
                        ", entry 0x%" PRIx64, machine->kernel_filename,
                        lowaddr, highaddr, entry);
            nms->reset_pc = entry;
        } else {
            size = load_image_targphys(machine->kernel_filename,
                                       SDRAM_MEM_BASE, SDRAM_MEM_SIZE);
            if (size < 0) {
                error_report("could not load \"%s\" at 0x%x",
                             machine->kernel_filename,
                             (unsigned)SDRAM_MEM_BASE);
                exit(1);
            }
            info_report("loaded 0x%zx raw bytes at 0x%x", (size_t)size,
                        (unsigned)SDRAM_MEM_BASE);
            nms->reset_pc = SDRAM_MEM_BASE;
        }
    }
}

static char *ipod_classic_get_bootrom_path(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    return g_strdup(nms->bootrom_path);
}

static void ipod_classic_set_bootrom_path(Object *obj, const char *value,
                                          Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!g_file_test(value, G_FILE_TEST_EXISTS)) {
        error_report("bootrom at path \"%s\" must exist", value);
        exit(1);
    }
    g_strlcpy(nms->bootrom_path, value, sizeof(nms->bootrom_path));
}

static char *ipod_classic_get_storage(Object *obj, Error **errp)
{
    return g_strdup(IPOD_CLASSIC_MACHINE(obj)->ce_ata ? "ce-ata" : "ata");
}

static void ipod_classic_set_storage(Object *obj, const char *value,
                                     Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (nms->ata) {
        error_setg(errp, "storage can only be set at start-up");
    } else if (!strcmp(value, "ata")) {
        nms->ce_ata = false;
    } else if (!strcmp(value, "ce-ata")) {
        nms->ce_ata = true;
    } else {
        error_setg(errp, "storage must be ata or ce-ata, not \"%s\"", value);
    }
}

static char *ipod_classic_get_usb_host(Object *obj, Error **errp)
{
    return g_strdup(IPOD_CLASSIC_MACHINE(obj)->usb_host);
}

static void ipod_classic_set_usb_host(Object *obj, const char *value,
                                      Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    g_strlcpy(nms->usb_host, value, sizeof(nms->usb_host));
}

static char *ipod_classic_get_sysinfo_path(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    return g_strdup(nms->sysinfo_path);
}

static void ipod_classic_set_sysinfo_path(Object *obj, const char *value,
                                          Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!g_file_test(value, G_FILE_TEST_EXISTS)) {
        error_report("sysinfo at path \"%s\" must exist", value);
        exit(1);
    }
    g_strlcpy(nms->sysinfo_path, value, sizeof(nms->sysinfo_path));
}

static bool ipod_classic_get_semihosting(Object *obj, Error **errp)
{
    return IPOD_CLASSIC_MACHINE(obj)->semihosting;
}

static void ipod_classic_set_semihosting(Object *obj, bool value, Error **errp)
{
    IPOD_CLASSIC_MACHINE(obj)->semihosting = value;
}

static const char *const ipod_classic_power_names[] = {
    [IPOD_CLASSIC_PMU_POWER_BATTERY] = "battery",
    [IPOD_CLASSIC_PMU_POWER_USB] = "usb",
    [IPOD_CLASSIC_PMU_POWER_ADAPTER] = "adapter",
};

static char *ipod_classic_get_power(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->pmu) {
        error_setg(errp, "power: the PMU does not exist yet");
        return NULL;
    }
    return g_strdup(ipod_classic_power_names[nms->pmu->power]);
}

static void ipod_classic_set_power(Object *obj, const char *value, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->pmu) {
        error_setg(errp, "power: the PMU does not exist yet; use PMUCHARGER "
                   "to choose the power at start-up");
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(ipod_classic_power_names); i++) {
        if (!strcmp(value, ipod_classic_power_names[i])) {
            ipod_classic_pmu_set_power(nms->pmu, i);
            return;
        }
    }
    error_setg(errp, "power must be battery, usb or adapter, not \"%s\"", value);
}

static bool ipod_classic_get_hold(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->pmu) {
        error_setg(errp, "hold: the PMU does not exist yet");
        return false;
    }
    return nms->pmu->hold;
}

static void ipod_classic_set_hold(Object *obj, bool value, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->pmu) {
        error_setg(errp, "hold: the PMU does not exist yet");
        return;
    }
    ipod_classic_pmu_set_hold(nms->pmu, value);
}

static void ipod_classic_get_battery(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!nms->pmu) {
        error_setg(errp, "battery: the PMU does not exist yet");
        return;
    }
    value = nms->pmu->battery_raw;
    visit_type_uint32(v, name, &value, errp);
}

static void ipod_classic_set_battery(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!nms->pmu) {
        error_setg(errp, "battery: the PMU does not exist yet; use PMUBATT "
                   "to choose the reading at start-up");
        return;
    }
    if (value > S5L8702_PMU_ADC_MAX) {
        error_setg(errp, "battery must be 0 to %d, not %" PRIu32,
                   S5L8702_PMU_ADC_MAX, value);
        return;
    }
    ipod_classic_pmu_set_battery(nms->pmu, value);
}

static bool ipod_classic_get_accessory(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->pmu) {
        error_setg(errp, "accessory: the PMU does not exist yet");
        return false;
    }
    return nms->pmu->accessory;
}

static void ipod_classic_set_accessory(Object *obj, bool value, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->pmu) {
        error_setg(errp, "accessory: the PMU does not exist yet; use "
                   "PMUACCESSORY to plug one in at start-up");
        return;
    }
    if (nms->uart0 && !value) {
        ipod_classic_uart_cut_line(nms->uart0);
    }
    ipod_classic_pmu_set_accessory(nms->pmu, value, nms->pmu->accessory_ohms);
}

static void ipod_classic_get_accessory_id(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!nms->pmu) {
        error_setg(errp, "accessory-id: the PMU does not exist yet");
        return;
    }
    value = nms->pmu->accessory_ohms;
    visit_type_uint32(v, name, &value, errp);
}

static void ipod_classic_set_accessory_id(Object *obj, Visitor *v,
                                          const char *name, void *opaque,
                                          Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!nms->pmu) {
        error_setg(errp, "accessory-id: the PMU does not exist yet");
        return;
    }
    ipod_classic_pmu_set_accessory(nms->pmu, nms->pmu->accessory, value);
}

static char *ipod_classic_get_tv_status(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->tvout) {
        error_setg(errp, "tv-status: the TV encoder does not exist yet");
        return NULL;
    }
    return ipod_classic_tvout_status(nms->tvout);
}

static bool ipod_classic_get_tv_cable(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    return nms->tvout && nms->tvout->cable;
}

static void ipod_classic_set_tv_cable(Object *obj, bool value, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->tvout) {
        error_setg(errp, "tv-cable: the TV encoder does not exist yet");
        return;
    }
    nms->tvout->cable = value;
}

static char *ipod_classic_get_video_status(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->vdec) {
        error_setg(errp, "video-status: the video decoder does not exist yet");
        return NULL;
    }
    return ipod_classic_vdec_status(nms->vdec);
}

static char *ipod_classic_get_line_in(Object *obj, Error **errp)
{
    return g_strdup(ipod_classic_audioin_get(IPOD_CLASSIC_AUDIOIN_LINE));
}

static void ipod_classic_set_line_in(Object *obj, const char *value,
                                     Error **errp)
{
    ipod_classic_audioin_set(IPOD_CLASSIC_AUDIOIN_LINE, value, errp);
}

static char *ipod_classic_get_headset_mic(Object *obj, Error **errp)
{
    return g_strdup(ipod_classic_audioin_get(IPOD_CLASSIC_AUDIOIN_HEADSET));
}

static void ipod_classic_set_headset_mic(Object *obj, const char *value,
                                         Error **errp)
{
    ipod_classic_audioin_set(IPOD_CLASSIC_AUDIOIN_HEADSET, value, errp);
}

static bool ipod_classic_get_headset(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    return nms->mikey && nms->mikey->present;
}

static void ipod_classic_set_headset(Object *obj, bool value, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->mikey || !nms->gpio) {
        error_setg(errp, "headset: the machine does not exist yet");
        return;
    }
    if (value != nms->mikey->present) {
        ipod_classic_mikey_set_headset(nms->mikey, value);
        ipod_classic_gpio_replug_jack(nms->gpio);
    }
}

static bool ipod_classic_get_headphones(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    return nms->gpio && !nms->gpio->jack_empty &&
           !(nms->mikey && nms->mikey->present);
}

static void ipod_classic_set_headphones(Object *obj, bool value, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->mikey || !nms->gpio) {
        error_setg(errp, "headphones: the machine does not exist yet");
        return;
    }
    if (nms->mikey->present) {
        error_setg(errp, "headphones: a headset is in the jack");
        return;
    }
    if (value && nms->gpio->jack_empty) {
        ipod_classic_gpio_replug_jack(nms->gpio);
    } else if (!value) {
        ipod_classic_gpio_empty_jack(nms->gpio);
    }
}

static const char *const headset_buttons[] = {
    [MIKEY_BUTTON_NONE] = "none",
    [MIKEY_BUTTON_CENTER] = "center",
    [MIKEY_BUTTON_UP] = "up",
    [MIKEY_BUTTON_DOWN] = "down",
};

static char *ipod_classic_get_headset_button(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    return g_strdup(headset_buttons[nms->mikey ? nms->mikey->button : 0]);
}

static void ipod_classic_set_headset_button(Object *obj, const char *value,
                                            Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->mikey || !nms->mikey->present) {
        error_setg(errp, "headset-button: no headset is plugged in");
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(headset_buttons); i++) {
        if (!strcmp(value, headset_buttons[i])) {
            ipod_classic_mikey_set_button(nms->mikey, i);
            return;
        }
    }
    error_setg(errp, "headset-button must be none, center, up or down, "
               "not '%s'", value);
}

static char *ipod_classic_get_accessory_power(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t mv;
    bool on;

    if (!nms->pmu) {
        error_setg(errp, "accessory-power: the PMU does not exist yet");
        return NULL;
    }
    on = ipod_classic_pmu_accessory_power(nms->pmu, &mv);
    return g_strdup_printf("%s %u", on ? "on" : "off", mv);
}

static void ipod_classic_get_serial_rate(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!nms->uart0) {
        error_setg(errp, "serial-rate: the UART does not exist yet");
        return;
    }
    value = nms->uart0->host_rate;
    visit_type_uint32(v, name, &value, errp);
}

static void ipod_classic_set_serial_rate(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!nms->uart0) {
        error_setg(errp, "serial-rate: the UART does not exist yet");
        return;
    }
    if (value < 300 || value > 3000000) {
        error_setg(errp, "serial-rate must be 300 to 3000000, not %" PRIu32,
                   value);
        return;
    }
    ipod_classic_uart_set_host_line(nms->uart0, value,
                                    &nms->uart0->host_format);
}

static char *ipod_classic_get_serial_format(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    IPodClassicUARTFormat *f;

    if (!nms->uart0) {
        error_setg(errp, "serial-format: the UART does not exist yet");
        return NULL;
    }
    f = &nms->uart0->host_format;
    return g_strdup_printf("%u%c%u", f->data_bits, f->parity, f->stop_bits);
}

static void ipod_classic_set_serial_format(Object *obj, const char *value,
                                           Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    IPodClassicUARTFormat f;

    if (!nms->uart0) {
        error_setg(errp, "serial-format: the UART does not exist yet");
        return;
    }
    if (!ipod_classic_uart_parse_format(value, &f)) {
        error_setg(errp, "serial-format is data bits 5-8, parity N/O/E/M/S "
                   "and stop bits 1-2, such as 8N1, not \"%s\"", value);
        return;
    }
    ipod_classic_uart_set_host_line(nms->uart0, nms->uart0->host_rate, &f);
}

static char *ipod_classic_get_serial_line(Object *obj, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);

    if (!nms->uart0) {
        error_setg(errp, "serial-line: the UART does not exist yet");
        return NULL;
    }
    return ipod_classic_uart_describe(nms->uart0);
}

static void ipod_classic_get_speed(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value = nms->timer ? nms->timer->time_scale : 1;

    visit_type_uint32(v, name, &value, errp);
}

/*
 * The instruction rate follows the CPU clock the guest programs (cpu-mips is
 * the rate at 216 MHz) and the speed, so the CPU keeps its pace against the
 * timer block: speed 16 runs the whole machine 16 times faster, as far as the
 * host keeps up.
 */
static void ipod_classic_apply_cpu_rate(IPodClassicMachineState *nms)
{
    uint32_t scale = nms->timer ? nms->timer->time_scale : 1;
    uint32_t hz = nms->clock0 ? nms->clock0->cpu_hz : S5L8702_PLL_HZ;

    if (nms->cpu_ps && hz) {
        icount_set_ps_per_insn(MAX(1, muldiv64(nms->cpu_ps, S5L8702_PLL_HZ, hz)
                                      / scale));
        /* Cycles per instruction at 216 MHz, which is what cpu-mips means. */
        arm_cache_model.cpi256 = MAX(1, muldiv64(nms->cpu_ps, 256 * 216,
                                                 1000000));
    }
}

static void ipod_classic_cpu_hz_changed(void *opaque)
{
    ipod_classic_apply_cpu_rate(opaque);
}

static void ipod_classic_set_speed(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!nms->timer) {
        error_setg(errp, "speed: the timers do not exist yet");
        return;
    }
    if (value < 1 || value > IPOD_CLASSIC_TIMER_MAX_SCALE) {
        error_setg(errp, "speed must be 1 to %d, not %" PRIu32,
                   IPOD_CLASSIC_TIMER_MAX_SCALE, value);
        return;
    }
    ipod_classic_timer_set_scale(nms->timer, value);
    ipod_classic_apply_cpu_rate(nms);
}

static void ipod_classic_get_cpu_mips(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value = nms->cpu_ps ? (1000000 + nms->cpu_ps / 2) / nms->cpu_ps
                                 : 0;

    visit_type_uint32(v, name, &value, errp);
}

static void ipod_classic_flush_tbs(CPUState *cpu, run_on_cpu_data data)
{
    tb_flush(cpu);
}

static void ipod_classic_set_cpu_mips(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!nms->cpu_ps) {
        error_setg(errp, "cpu-mips: the CPU runs at host speed; start with "
                   "-icount mips=N to pace it");
        return;
    }
    if (value < 1 || value > 1000000) {
        error_setg(errp, "cpu-mips must be 1 to 1000000, not %" PRIu32, value);
        return;
    }
    nms->cpu_ps = (1000000 + value / 2) / value;
    ipod_classic_apply_cpu_rate(nms);
    /*
     * Translated code holds the cache model's costs at the old rate. The
     * vCPU may be running it, so flush from its own exclusive section.
     */
    if (arm_cache_model.enabled && first_cpu) {
        async_safe_run_on_cpu(first_cpu, ipod_classic_flush_tbs,
                              RUN_ON_CPU_NULL);
    }
}

static void ipod_classic_get_cpu_hz(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(obj);
    uint32_t value = nms->clock0 ? nms->clock0->cpu_hz : 0;

    visit_type_uint32(v, name, &value, errp);
}

static bool ipod_classic_get_cache_model(Object *obj, Error **errp)
{
    return IPOD_CLASSIC_MACHINE(obj)->cache_model;
}

static void ipod_classic_set_cache_model(Object *obj, bool value, Error **errp)
{
    IPOD_CLASSIC_MACHINE(obj)->cache_model = value;
}

static void ipod_classic_get_insns(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    uint64_t value = icount_enabled() ? icount_get_raw() : 0;

    visit_type_uint64(v, name, &value, errp);
}

static void ipod_classic_get_cpu_late_ms(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    uint64_t value = icount_enabled() ? icount_get_align_slip() / 1000000 : 0;

    visit_type_uint64(v, name, &value, errp);
}

static void ipod_classic_instance_init(Object *obj)
{
    object_property_add_str(obj, "bootrom", ipod_classic_get_bootrom_path,
                            ipod_classic_set_bootrom_path);
    object_property_set_description(obj, "bootrom",
                                    "Path to the S5L8702 bootrom binary");
    object_property_add_str(obj, "sysinfo", ipod_classic_get_sysinfo_path,
                            ipod_classic_set_sysinfo_path);
    object_property_set_description(obj, "sysinfo",
        "Path to a 0x120-byte SysInfo block from a real device, handed to "
        "the OS instead of the synthesised 6G one. Firmware 2.0.x needs a "
        "hardware id of 0x00130300 or later");

    object_property_add_str(obj, "storage", ipod_classic_get_storage,
                            ipod_classic_set_storage);
    object_property_set_description(obj, "storage",
        "The bus the disk is on: ata, or ce-ata for the drive of the thick "
        "2007 iPod classic");

    object_property_add_str(obj, "usb-host", ipod_classic_get_usb_host,
                            ipod_classic_set_usb_host);
    object_property_set_description(obj, "usb-host",
        "Id of a chardev that carries the USB host link: a program on the "
        "other end plugs into the OTG core, enumerates it and moves data. "
        "See ipod_classic_usb_otg.c for the protocol.");

    /*
     * Apple's retailOS is built against ARM's own C library with the
     * semihosting retarget left in: 131 "svc 0x123456" sites in the image,
     * 115 of them preceded by "mov r0, #4", which is SYS_WRITE0. It also ships
     * RTXCbug, the RTXC kernel's interactive debugger, whose prompt strings
     * ("** RTXCbug - ", "RTXCbug> ", "Bad command") sit at 0x0827bd79 and are
     * printed the same way. With semihosting off those SVCs go to a vector the
     * firmware may not have installed and the machine dies quietly; with it on
     * the firmware tells us what it thinks is wrong. Costs nothing when
     * nothing is printed, so it is on by default.
     */
    IPOD_CLASSIC_MACHINE(obj)->semihosting = true;
    object_property_add_bool(obj, "semihosting", ipod_classic_get_semihosting,
                             ipod_classic_set_semihosting);
    object_property_set_description(obj, "semihosting",
        "Answer ARM semihosting calls (SVC 0x123456). Apple's retailOS prints "
        "its diagnostics through them. Turn it off to see the firmware take "
        "the SVC vector instead.");

    object_property_add_str(obj, "power", ipod_classic_get_power,
                            ipod_classic_set_power);
    object_property_set_description(obj, "power",
        "External power the PMU reports: battery, usb or adapter. Settable "
        "while running (qom-set /machine power usb); the start-up value "
        "comes from PMUCHARGER.");

    object_property_add_bool(obj, "hold", ipod_classic_get_hold,
                             ipod_classic_set_hold);
    object_property_set_description(obj, "hold",
        "Hold switch position: true is locked. Starts unlocked; settable "
        "while running (qom-set /machine hold true), which raises the PMU's "
        "hold interrupt.");

    object_property_add(obj, "battery", "uint32", ipod_classic_get_battery,
                        ipod_classic_set_battery, NULL, NULL);
    object_property_set_description(obj, "battery",
        "Raw battery-sense reading the PMU's A/D converter returns, 0 to "
        "1023. Settable while running (qom-set /machine battery 600); the "
        "start-up value comes from PMUBATT, default 844.");

    object_property_add_bool(obj, "accessory", ipod_classic_get_accessory,
                             ipod_classic_set_accessory);
    object_property_set_description(obj, "accessory",
        "A dock accessory is plugged in. Settable while running (qom-set "
        "/machine accessory true), which raises the PMU's EXTON3 interrupt; "
        "PMUACCESSORY=OHMS plugs one in at start-up.");

    object_property_add(obj, "accessory-id", "uint32",
                        ipod_classic_get_accessory_id,
                        ipod_classic_set_accessory_id, NULL, NULL);
    object_property_set_description(obj, "accessory-id",
        "The plugged-in accessory's identify resistor in ohms, read through "
        "the PMU's ADCIN1. Default 500000.");

    object_property_add_str(obj, "accessory-power",
                            ipod_classic_get_accessory_power, NULL);
    object_property_set_description(obj, "accessory-power",
        "The accessory supply (PMU HCLDO): \"on\" or \"off\" and its "
        "voltage in mV.");

    object_property_add_str(obj, "line-in", ipod_classic_get_line_in,
                            ipod_classic_set_line_in);
    object_property_set_description(obj, "line-in",
        "What plays into the dock connector's line-in: silence, "
        "tone[,hz=N][,db=N][,beat=N][,noise=N], noise[,db=N], "
        "wav[,db=N][,noise=N],path=FILE or live. Settable while running.");
    object_property_add_str(obj, "headset-mic", ipod_classic_get_headset_mic,
                            ipod_classic_set_headset_mic);
    object_property_set_description(obj, "headset-mic",
        "What the headphone jack's microphone hears, written like line-in.");
    object_property_add_bool(obj, "headset", ipod_classic_get_headset,
                             ipod_classic_set_headset);
    object_property_set_description(obj, "headset",
        "A headset with a microphone and a remote is in the headphone jack "
        "in place of plain headphones. Settable while running.");
    object_property_add_bool(obj, "headphones", ipod_classic_get_headphones,
                             ipod_classic_set_headphones);
    object_property_set_description(obj, "headphones",
        "Plain headphones are in the headphone jack. Without them and "
        "without a headset the jack is empty. Settable while running.");
    object_property_add_str(obj, "headset-button",
                            ipod_classic_get_headset_button,
                            ipod_classic_set_headset_button);
    object_property_set_description(obj, "headset-button",
        "The headset button held down now: none, center, up or down.");

    object_property_add_bool(obj, "tv-cable", ipod_classic_get_tv_cable,
                             ipod_classic_set_tv_cable);
    object_property_set_description(obj, "tv-cable",
        "Whether a TV cable is in the dock connector. The TV picture exists "
        "only with one. The firmware is not told.");
    object_property_add_str(obj, "tv-status", ipod_classic_get_tv_status,
                            NULL);
    object_property_set_description(obj, "tv-status",
        "The cable, and TV out as the guest programmed it: running, standard, output, scan, "
        "fields sent and the layers shown. Read-only.");

    object_property_add_str(obj, "video-status", ipod_classic_get_video_status,
                            NULL);
    object_property_set_description(obj, "video-status",
        "The video decoder since the last reset: codec and size of the last "
        "picture, pictures written, and frames that got none. Read-only.");

    object_property_add(obj, "serial-rate", "uint32",
                        ipod_classic_get_serial_rate,
                        ipod_classic_set_serial_rate, NULL, NULL);
    object_property_set_description(obj, "serial-rate",
        "The rate in bit/s at which the far end of the dock serial line "
        "sends and listens. Default 57600.");

    object_property_add_str(obj, "serial-format",
                            ipod_classic_get_serial_format,
                            ipod_classic_set_serial_format);
    object_property_set_description(obj, "serial-format",
        "The far end's frame format, such as 8N1 or 8E1. Default 8N1.");

    object_property_add_str(obj, "serial-line", ipod_classic_get_serial_line,
                            NULL);
    object_property_set_description(obj, "serial-line",
        "The dock UART as the guest programmed it, with byte counters.");

    object_property_add(obj, "speed", "uint32", ipod_classic_get_speed,
                        ipod_classic_set_speed, NULL, NULL);
    object_property_set_description(obj, "speed",
        "Run the S5L8702 timer block 1 to 64 times faster than programmed, so "
        "the firmware's kernel tick and microsecond counter, and with them "
        "guest time, pass that much faster. Settable while running "
        "(qom-set /machine speed 16). Device timers (wheel, LCD, I2C, audio) "
        "and the PMU RTC keep real time, so use 1 for input and audio. Disk "
        "timing delays and a paced CPU (cpu-mips) scale with it.");

    object_property_add(obj, "cpu-mips", "uint32", ipod_classic_get_cpu_mips,
                        ipod_classic_set_cpu_mips, NULL, NULL);
    object_property_set_description(obj, "cpu-mips",
        "Million guest instructions per second of guest time with the CPU "
        "at 216 MHz and speed 1, 0 when the CPU runs at host speed. The rate "
        "follows the CPU clock the guest programs (cpu-hz). Start with "
        "-icount mips=N,align=on to pace the CPU in real time; settable "
        "while running (qom-set /machine cpu-mips 100). A shift keeps the "
        "plain instruction clock.");

    object_property_add(obj, "cpu-hz", "uint32", ipod_classic_get_cpu_hz,
                        NULL, NULL, NULL);
    object_property_set_description(obj, "cpu-hz",
        "ARM core clock the guest has programmed into the clock block "
        "(CG16_SYS and CLKCON1), in Hz.");

    object_property_add(obj, "insns", "uint64", ipod_classic_get_insns,
                        NULL, NULL, NULL);
    object_property_set_description(obj, "insns",
        "Guest instructions executed since start-up under -icount, plus the "
        "instruction time cache misses cost, 0 without -icount. Exact while "
        "the machine is stopped.");

    /*
     * The ARM926EJ-S cache model, measured against an iPod classic running
     * a CPU benchmark at 216 MHz (alu, memcpy, pointer chase, framebuffer
     * fill, text; each within 5%): straight-line code that stays in the
     * caches retires about 209 million instructions a second (cpu-mips). A
     * taken branch costs 2 cycles more, a single load 1, LDM and STM 1 for
     * each register past the first; a read that misses costs about 35 after
     * the write buffer has emptied, 17 more right after writes, and the
     * write buffer passes one store to SDRAM about every 9.
     */
    IPOD_CLASSIC_MACHINE(obj)->cache_model = true;
    object_property_add_bool(obj, "cache-model", ipod_classic_get_cache_model,
                             ipod_classic_set_cache_model);
    object_property_set_description(obj, "cache-model",
        "With -icount, model the ARM926's 16 KB instruction and data caches "
        "and charge each miss as guest time. Read at start-up.");
    arm_cache_model.read_miss = 35;
    arm_cache_model.write_drain = 9;
    arm_cache_model.write_depth = 16;
    arm_cache_model.turnaround = 17;
    arm_cache_model.branch = 2;
    arm_cache_model.multiple = 1;
    arm_cache_model.load = 1;
    arm_cache_model.writeback = 30;
    arm_cache_model.uncached_read = 20;
    arm_cache_model.fast = 1;
    arm_cache_model.device = 10;
    {
        static const struct {
            const char *name;
            uint32_t *field;
            const char *what;
        } costs[] = {
            { "cache-read-miss", &arm_cache_model.read_miss,
              "a line fill from SDRAM" },
            { "cache-write-drain", &arm_cache_model.write_drain,
              "the write buffer writing one store to SDRAM" },
            { "cache-writeback", &arm_cache_model.writeback,
              "writing back a dirty line" },
            { "cache-turnaround", &arm_cache_model.turnaround,
              "a read from SDRAM right after writes" },
            { "cache-branch", &arm_cache_model.branch,
              "a taken branch on top of its instruction (read when code is "
              "translated)" },
            { "cache-load", &arm_cache_model.load,
              "a single load, the load-use interlock on average (read when "
              "code is translated)" },
            { "cache-multiple", &arm_cache_model.multiple,
              "each LDM/STM register past the first (read when code is "
              "translated)" },
            { "cache-uncached-read", &arm_cache_model.uncached_read,
              "a read from uncached SDRAM" },
            { "cache-iram", &arm_cache_model.fast,
              "a data access to IRAM" },
            { "cache-device", &arm_cache_model.device,
              "a device register access" },
        };
        object_property_add_uint32_ptr(obj, "cache-write-depth",
                                       &arm_cache_model.write_depth,
                                       OBJ_PROP_FLAG_READWRITE);
        object_property_set_description(obj, "cache-write-depth",
            "Stores the write buffer holds before the core waits. Settable "
            "while running.");
        for (int i = 0; i < ARRAY_SIZE(costs); i++) {
            g_autofree char *desc =
                g_strdup_printf("CPU cycles the cache model charges for %s. "
                                "Settable while running.", costs[i].what);
            object_property_add_uint32_ptr(obj, costs[i].name, costs[i].field,
                                           OBJ_PROP_FLAG_READWRITE);
            object_property_set_description(obj, costs[i].name, desc);
        }
    }

    object_property_add(obj, "cpu-late-ms", "uint64",
                        ipod_classic_get_cpu_late_ms, NULL, NULL, NULL);
    object_property_set_description(obj, "cpu-late-ms",
        "With -icount align=on: how much real time the guest fell behind "
        "and wrote off because the host could not keep its pace.");
}

static inline qemu_irq s5l8702_get_irq(IPodClassicMachineState *s, int n)
{
    return s->irq[n / S5L8702_VIC_SIZE][n % S5L8702_VIC_SIZE];
}

/* VBUS from the PMU feeds the OTG core and the PHY alike. */
static void ipod_classic_set_vbus(void *opaque, int n, int level)
{
    IPodClassicMachineState *nms = opaque;

    qemu_set_irq(qdev_get_gpio_in_named(nms->usb_otg, "vbus", 0), level);
    qemu_set_irq(qdev_get_gpio_in_named(nms->usb_phy, "vbus", 0), level);
}

/*
 * Peripherals we know the address of but have not modelled. Registering them
 * keeps stray accesses out of the "unassigned memory" path and makes -d unimp
 * report which block the guest is talking to.
 */
static const struct { const char *name; hwaddr base; hwaddr size; }
ipod_classic_unimplemented[] = {
    /* s5l8702.sha1 (0x38000000) is a real device now; see the machine init. */
    { "s5l8702.miu",      MIU_MEM_BASE,      0x100000 },
    /* DMAC0 and DMAC1 are real PL080s now; see the machine init. */
    /* s5l8702.usb-otg (0x38400000) is a real device now; see below. */
    /* s5l8702.sm1 (0x38500000) is a real (minimal) device now; see below. */
    { "s5l8702.usb-hc",   USB_HC_MEM_BASE,   0x100000 },
    { "s5l8702.usb-fc",   USB_FC_MEM_BASE,   0x100000 },
    { "s5l8702.ata-unk",  ATA_UNK_MEM_BASE,  0x100000 },
    { "s5l8702.adm-sfr",  ADM_SFR_MEM_BASE,  0x100000 },
    { "s5l8702.fmc",      FMC_MEM_BASE,      0x100000 },
    /* s5l8702.eic (0x39A00000) is a real device now; see the machine init. */
    { "s5l8702.int",      INT_MEM_BASE,      0x100000 },
    { "s5l8702.ecc",      ECC_MEM_BASE,      0x100000 },
    /* The click wheel is a real device now; see the machine init. */
    /* s5l8702.usb-phy (0x3C400000) is a real device now; see below. */
    { "s5l8702.wdt",      WDT_MEM_BASE,      0x100000 },
    /* s5l8702.i2s is a real device now; see the machine init. */
    { "s5l8702.spdif",    SPDIF_MEM_BASE,    0x100000 },
    { "s5l8702.spi0",     SPI0_MEM_BASE,     0x100000 },
    { "s5l8702.adc",      ADC_MEM_BASE,      0x100000 },
    { "s5l8702.chipid",   CHIPID_MEM_BASE,   0x100000 },
    { "s5l8702.rtc",      RTC_MEM_BASE,      0x100000 },
    { "s5l8702.adm",      ADM_MEM_BASE,      0x100000 },
};

/*
 * Everything in the peripheral window that is not one of the blocks above.
 * Same behaviour as create_unimplemented_device(), but one region for the
 * whole window and at a lower priority so the named blocks stay on top.
 */
static uint64_t ipod_classic_io_floor_read(void *opaque, hwaddr offset,
                                           unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "s5l8702.io: read  (size %d, addr 0x%08" PRIx64
                  ")\n", size, (uint64_t)(IO_WINDOW_BASE + offset));
    return 0;
}

static void ipod_classic_io_floor_write(void *opaque, hwaddr offset,
                                        uint64_t value, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "s5l8702.io: write (size %d, addr 0x%08" PRIx64
                  ", value 0x%" PRIx64 ")\n", size,
                  (uint64_t)(IO_WINDOW_BASE + offset), value);
}

static const MemoryRegionOps ipod_classic_io_floor_ops = {
    .read = ipod_classic_io_floor_read,
    .write = ipod_classic_io_floor_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

/*
 * The block at 0x3C100000, which no source we have names.
 *
 * Rockbox does not know it exists on this chip: the one 0x3C100000 in
 * s5l87xx.h is LCD_BASE, and it sits under "#if CONFIG_CPU==S5L8700", so it
 * describes a different SoC. freemyipod's model has nothing there either.
 * Everything below is from Apple's own code.
 *
 * Exactly three instructions in the whole 9.9 MB image reference this base --
 * found by scanning for the literal word 0x3C100000 and then for every
 * pc-relative LDR that resolves to one of those words, so the list is complete
 * rather than merely what turned up:
 *
 *   0x08031d9c  str r0,[r1,#8]     seed  = sum of seven bytes from 0x08295294
 *                                        + TECNT + the word at 0x3C700008
 *   0x08327738  str #0,[r1]        writes ZERO to +0
 *   0x08327760  "while (!([+0] & 7)) ; return [+4]"
 *
 * The third addend is NOT a previous seed read back from this block, which is
 * what an earlier version of this comment said: the literal at 0x08031de0 is
 * 0x3C700000, i.e. TIMER_BASE, and +0x08 is TADATA0. The seed is stirred with
 * two independent timer reads, and nothing ever reads +4 or +8 of this block
 * back -- so the seed register here is write-only as far as the guest is
 * concerned.
 *
 * Read in context: 0x08327714 takes a critical section and then writes that
 * zero; 0x08031d30 seeds +8, draws twenty words through 0x08327760
 * discarding nineteen, and releases the section via 0x08327750. Drawing and
 * throwing away the first outputs of a freshly seeded generator is an RNG
 * idiom, and the seed is stirred with a free-running timer count (0x08015748
 * is a veneer to 0x22001EC4, which is "return TECNT"). Nothing else fits: no
 * fresh input is written between the twenty reads, so a hash or checksum unit
 * would return the same word each time and the loop would have no purpose.
 *
 * The identity of the block is therefore INFERRED, and its name and any other
 * registers are UNDETERMINED. The three-register contract above is VERIFIED.
 *
 * One consequence of that contract is worth spelling out, because getting it
 * wrong is a silent hang. There is no enable bit. No instruction anywhere
 * writes a non-zero value to +0; the only write is the zero at 0x08327738, and
 * it happens BEFORE the twenty reads, not after them. So "+0 reads ready only
 * once the guest has enabled the block" deadlocks on the very first draw --
 * 0x08327760 spins with no timeout and no escape. The ready bits have to be
 * set on their own, which is what the model does.
 *
 * The generator is a plain 32-bit LCG seeded from what the guest wrote, so a
 * given boot produces the same sequence twice. Reproducibility is worth more
 * here than unpredictability; the firmware only wants variety.
 *
 * Measured, so that nobody credits this block with more than it does: with a
 * disk attached the retailOS never touches 0x3C100000 at all -- 0x08327760
 * does not appear in a -d in_asm log of that boot. The block is only reached
 * on the diskless path, where it is called once per boot attempt, and the
 * seeding site 0x08031d9c never runs in either, so s->seed stays zero.
 */
#define S5L8702_RNG_MEM_BASE   0x3c100000
#define S5L8702_RNG_MEM_SIZE   0x10
#define S5L8702_RNG_STATUS     0x00   /* read: ready in [2:0]. Written with 0. */
#define S5L8702_RNG_DATA       0x04
#define S5L8702_RNG_SEED       0x08

typedef struct {
    uint32_t seed;
    uint32_t state;
} S5L8702RNGState;

static uint64_t ipod_classic_rng_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    S5L8702RNGState *s = opaque;

    switch (offset) {
    case S5L8702_RNG_STATUS:
        /*
         * 0x08327760 spins on "& 7" with no timeout, and nothing ever enables
         * the block, so a word is always available. Which of the three bits
         * means what is UNDETERMINED: the firmware only tests them together.
         */
        return 7;
    case S5L8702_RNG_DATA:
        s->state = s->state * 1103515245u + 12345u;
        return s->state;
    case S5L8702_RNG_SEED:
        return s->seed;
    default:
        qemu_log_mask(LOG_UNIMP, "s5l8702.rng: read of +0x%" HWADDR_PRIx "\n",
                      offset);
        return 0;
    }
}

static void ipod_classic_rng_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size)
{
    S5L8702RNGState *s = opaque;

    switch (offset) {
    case S5L8702_RNG_STATUS:
        /* Only ever written with zero, and readiness does not depend on it. */
        break;
    case S5L8702_RNG_SEED:
        s->seed = value;
        s->state = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "s5l8702.rng: write of 0x%" PRIx64
                      " to +0x%" HWADDR_PRIx "\n", value, offset);
        break;
    }
}

static const MemoryRegionOps ipod_classic_rng_ops = {
    .read = ipod_classic_rng_read,
    .write = ipod_classic_rng_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipod_classic_machine_init(MachineState *machine)
{
    IPodClassicMachineState *nms = IPOD_CLASSIC_MACHINE(machine);
    MemoryRegion *sysmem;
    AddressSpace *nsas;
    ARMCPU *cpu;
    DeviceState *dev;
    DeviceState *gpio;
    DriveInfo *flash = drive_get(IF_MTD, 0, 0);

    if (flash && !machine->kernel_filename && !nms->bootrom_path[0]) {
        nms->boot_flash = blk_by_legacy_dinfo(flash);
    }

    if (nms->semihosting) {
        qemu_semihosting_enable();
    }

    ipod_classic_cpu_setup(machine, &sysmem, &cpu, &nsas);
    nms->cpu = cpu;
    nms->nsas = nsas;

    nms->sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(nms->sysclk, 12000000ULL);

    ipod_classic_memory_setup(machine, sysmem, nsas);

    /* VIC0 drives the CPU, VIC1 daisy-chains into it. */
    nms->irq = g_malloc0(sizeof(qemu_irq *) * S5L8702_VIC_N);

    dev = pl192_manual_init("vic0",
                            qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ),
                            qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ), NULL);
    nms->vic0 = PL192(dev);
    memory_region_add_subregion(sysmem, VIC0_MEM_BASE, &nms->vic0->iomem);
    nms->irq[0] = g_malloc0(sizeof(qemu_irq) * S5L8702_VIC_SIZE);
    for (int i = 0; i < S5L8702_VIC_SIZE; i++) {
        nms->irq[0][i] = qdev_get_gpio_in(dev, i);
    }

    dev = pl192_manual_init("vic1", NULL);
    nms->vic1 = PL192(dev);
    memory_region_add_subregion(sysmem, VIC1_MEM_BASE, &nms->vic1->iomem);
    nms->irq[1] = g_malloc0(sizeof(qemu_irq) * S5L8702_VIC_SIZE);
    for (int i = 0; i < S5L8702_VIC_SIZE; i++) {
        nms->irq[1][i] = qdev_get_gpio_in(dev, i);
    }

    nms->vic1->daisy = nms->vic0;

    /* Clock and PLL block. */
    dev = qdev_new(TYPE_IPOD_CLASSIC_CLK);
    nms->clock0 = IPOD_CLASSIC_CLK(dev);
    nms->clock0->cpu_hz_changed = ipod_classic_cpu_hz_changed;
    nms->clock0->cpu_hz_opaque = nms;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, CLOCK0_MEM_BASE);

    /*
     * Timers. Channels A..D share IRQ 8 and E..H share IRQ 7; Rockbox drives
     * B for the 10 kHz kernel tick and F for the user timer.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_TIMER);
    nms->timer = IPOD_CLASSIC_TIMER(dev);
    /*
     * -icount mips=N paces the CPU like an iPod; a shift keeps QEMU's plain
     * instruction clock. The cache model's charges depend on how icount
     * splits its budget, which record/replay does by event count.
     */
    nms->cpu_ps = icount_get_configured_mips() ? icount_get_ps_per_insn() : 0;
    arm_cache_model.enabled = nms->cpu_ps && nms->cache_model &&
                              replay_mode == REPLAY_MODE_NONE;
    arm_cache_model.cpi256 = MAX(1, muldiv64(nms->cpu_ps, 256 * 216, 1000000));
    arm_cache_model.sdram_base[0] = SDRAM_MEM_BASE;
    arm_cache_model.sdram_base[1] = SDRAM_UNCACHED_MEM_BASE;
    arm_cache_model.sdram_size = SDRAM_MEM_SIZE;
    arm_cache_model.fast_base = IRAM0_MEM_BASE;
    arm_cache_model.fast_size = IRAM0_MEM_SIZE + IRAM1_MEM_SIZE;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, TIMER_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_TIMER_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                       s5l8702_get_irq(nms, S5L8702_TIMER32_IRQ));

    /*
     * I2C0, and the PCF50635 power management unit on it. Apple's retailOS
     * talks to the PMU before it does anything else, and 0x08325a20 waits on
     * the result with a retry loop and no way out, so this is what the boot
     * hangs on when it is missing.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_I2C);
    nms->i2c0 = IPOD_CLASSIC_I2C(dev);
    qdev_prop_set_uint32(dev, "reset-con", S5L8702_I2C_BOOTROM_CON);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, I2C0_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_I2C0_IRQ));
    nms->pmu = IPOD_CLASSIC_PMU(i2c_slave_create_simple(nms->i2c0->bus,
                                                        TYPE_IPOD_CLASSIC_PMU,
                                                        S5L8702_PMU_I2C_ADDR));

    /*
     * The CS42L55 audio codec, also on I2C0, at 7-bit 0x4A. The retailOS talks
     * to it when it brings up or starts the audio engine (osos cscodec_write at
     * 0x0808e1ac, and set_freq's cscodec_write(5, code)); while it did not exist
     * every write was NACKed and every read returned bus garbage, which is a
     * candidate for why selecting a song never engages playback. See
     * ipod_classic_cs42l55.c.
     */
    i2c_slave_create_simple(nms->i2c0->bus, TYPE_IPOD_CLASSIC_CS42L55,
                            S5L8702_CS42L55_I2C_ADDR);

    /* The headset controller, silent until a headset is plugged in. */
    nms->mikey = IPOD_CLASSIC_MIKEY(i2c_slave_create_simple(nms->i2c0->bus,
                                                    TYPE_IPOD_CLASSIC_MIKEY,
                                                    S5L8702_MIKEY_I2C_ADDR));

    /*
     * The disk. -drive if=ide,file=... attaches one, to this controller or,
     * with storage=ce-ata, to SDCI below. With none the controller
     * still answers, which is what lets the retailOS find out there is no
     * disk instead of spinning on ATA_PIO_READY for ever.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_ATA);
    nms->ata = IPOD_CLASSIC_ATA(dev);
    /* Disk delays are guest time, so they follow the speed setting. */
    nms->ata->timing.time_scale = &nms->timer->time_scale;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, ATA_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_ATA_IRQ));
    if (!nms->ce_ata) {
        ipod_classic_ata_init_drive(dev, drive_get(IF_IDE, 0, 0));
    }

    dev = qdev_new(TYPE_IPOD_CLASSIC_SDCI);
    nms->sdci = IPOD_CLASSIC_SDCI(dev);
    nms->sdci->timing.time_scale = &nms->timer->time_scale;
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, SDCI_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_MMC_IRQ));
    if (nms->ce_ata) {
        ipod_classic_sdci_init_drive(dev, drive_get(IF_IDE, 0, 0));
    }

    /*
     * The LCD command port. Both drivers we have spin on its status bits with
     * no timeout, so an unimplemented window here is not a zero read: it is a
     * hang. See ipod_classic_lcd.c.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_LCD);
    nms->lcd = IPOD_CLASSIC_LCD(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, LCD_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_LCD_IRQ));

    /*
     * The two DMA controllers, and this is what unblocks a boot with a disk.
     *
     * They are PrimeCell PL080s. Two independent sources say so and they agree:
     * Rockbox names them ("2 PL080 DMA controllers" at 0x38200000 and
     * 0x39900000, firmware/target/arm/s5l8702/dma-s5l8702.h:33-36), and the
     * register offsets the retailOS actually drives match pl080.h to the byte
     * -- +0x04 INTTCSTS, +0x08 INTTCCLR, +0x30 CONFIG, channels at
     * base + 0x100 + (ch << 5).
     *
     * WHY IT MATTERS, measured: after the ATA driver's two DMA reads complete
     * -- and they do complete, the ATA interrupt fires and its RTXC semaphore
     * is signalled -- the caller does a memcpy through DMAC0 channel 0
     * (0x2200844c, 0x1000 bytes) and then sleeps on the channel's semaphore in
     * 0x22008600 with KS_wait and NO timeout. Only DMAC0's terminal-count ISR
     * (registered at 0x080357f4 on IRQ 16, entry 0x22002810) can wake it. With
     * the block unimplemented that interrupt never came, so every boot with a
     * disk parked the storage task for ever and the volume was never mounted.
     *
     * Two details that are easy to get wrong:
     *  - the region is 0x1000, not 0x100000, so the rest of the 1 MB block
     *    still falls to the io floor and -d unimp will say so if the guest
     *    reaches for it;
     *  - the master port has to be system memory, because the guest programs
     *    the channel with the CACHED alias (0x0be55320) while the CPU runs on
     *    the uncached one (0x8be55320). Both have to land on the same DRAM.
     */
    dev = qdev_new(TYPE_PL080);
    object_property_set_link(OBJECT(dev), "downstream", OBJECT(sysmem),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, DMAC0_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_DMAC0_IRQ));
    PL080State *dmac0 = PL080(dev);

    dev = qdev_new(TYPE_PL080);
    object_property_set_link(OBJECT(dev), "downstream", OBJECT(sysmem),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, DMAC1_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_DMAC1_IRQ));

    /*
     * The display pipe at 0x38900000. No external source names this block; the
     * whole register map in ipod_classic_disp.h comes from Apple's own code.
     * It holds the panel geometry (+0x214 = 0x013f00ef, i.e. 319 and 239), the
     * three layer descriptors, nine source-address slots and three 256-entry
     * gamma tables, and the retailOS programs 793 distinct addresses in it on
     * every boot attempt.
     *
     * It was create_unimplemented_device() until now, and that was not a
     * neutral choice: six functions in the osos read-modify-write +0x008 and
     * one reads +0x200 back, so a zero readback silently threw away every
     * field written before it. Honest readback is the first thing this device
     * buys, before any question of composing a frame.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_DISP);
    nms->disp = IPOD_CLASSIC_DISP(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, DISP_MEM_BASE);
    /*
     * And this is the wire that finally puts a picture on the screen. The
     * panel behind the LCD port holds the image, but the retailOS never sends
     * it a pixel: it composes the frame in this block from layers in DRAM. So
     * the panel asks the pipe for the frame when it is about to be shown. See
     * the note in ipod_classic_lcd_gfx_update().
     */
    nms->lcd->disp = nms->disp;

    /* TV out, a second screen. It must come after the LCD, the first one. */
    dev = qdev_new(TYPE_IPOD_CLASSIC_TVOUT);
    dev->id = g_strdup(S5L8702_TV_ID);
    nms->tvout = IPOD_CLASSIC_TVOUT(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, TV_SCALER_MEM_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, TV_MIXER_MEM_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, TV_ENCODER_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_TVOUT_IRQ));

    /*
     * GPIO. Only one pin is modelled and it is the reason this device exists:
     * 0x080aeca4 reads pin 86 and the storage task turns it straight into
     * "mount the volume" or "there is no media" (see ipod_classic_gpio.h). With
     * the window unimplemented it read zero, the volume was never mounted, and
     * every boot WITH a disk parked the user-interface task in
     * "while (!ready) wait();" at 0x081228c4 -- which is why those boots
     * reached the RTXC idle loop and never drew anything.
     *
     * The pin follows whether a drive is attached, so a boot with no -drive is
     * unchanged.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_GPIO);
    qdev_prop_set_bit(dev, "media-present", drive_get(IF_IDE, 0, 0) != NULL);
    qdev_prop_set_bit(dev, "ce-ata", nms->ce_ata);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, GPIO_MEM_BASE);
    gpio = dev;
    nms->gpio = IPOD_CLASSIC_GPIO(dev);

    /*
     * The boot flash, from -drive if=mtd. Without one the port stays an
     * unmodelled block that reads zero.
     */
    if (flash) {
        DeviceState *chip;

        dev = qdev_new(TYPE_IPOD_CLASSIC_SPI);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FLASH_SPI_MEM_BASE);
        chip = qdev_new(S5L8702_FLASH_TYPE);
        qdev_prop_set_drive_err(chip, "drive", blk_by_legacy_dinfo(flash),
                                &error_fatal);
        ssi_realize_and_unref(chip, IPOD_CLASSIC_SPI(dev)->bus, &error_fatal);
        qdev_connect_gpio_out_named(gpio, "flash-cs", 0,
                                    qdev_get_gpio_in_named(chip, SSI_GPIO_CS,
                                                           0));
    }

    dev = qdev_new(TYPE_IPOD_CLASSIC_AES);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, AES_MEM_BASE);

    /*
     * The external interrupt controller and system-alive block at 0x39A00000.
     * The standby path spins on ALVCON and wakes through these groups; see
     * ipod_classic_eic.c. Group g drives VIC source 6 - g for groups 6..3 and
     * 33 - g for groups 2..0.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_EIC);
    nms->eic = IPOD_CLASSIC_EIC(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, EIC_MEM_BASE);
    for (int g = 0; g < S5L8702_EIC_GROUPS; g++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), g,
                           s5l8702_get_irq(nms, g >= 3 ? 6 - g : 33 - g));
    }

    /*
     * The click wheel at 0x3C200000, and with it the keyboard. This is what
     * makes the user interface usable rather than merely visible.
     *
     * It is interrupt driven, not polled, and that is a measurement rather
     * than a preference: in a 60 s boot the guest writes WHEELTX exactly five
     * times -- one polled transaction with its five retries -- and then never
     * touches the block again. What it does instead is register 0x080479a8 on
     * IRQ 23 (0x08047a68: mov r1,#23) and park its wheel task on kernel event
     * 5 for ever. With no interrupt there is no input, however honestly the
     * registers read back.
     *
     * The line itself was checked end to end before a byte of this was
     * written, because the 5G taught us that raising an IRQ proves nothing
     * (hw/arm/ipod_video/ipod_video_intc.c, the HI_IRQ gate): VIC0 INTENABLE
     * reads 0x01A3010F with the machine running, bit 23 set, and the IRAM
     * dispatcher at 0x22004DA0 reads both banks with no cross-condition.
     *
     * Keys, the same as the iPod-Video machine: q/e turn the wheel, enter is
     * SELECT, w is MENU, a/d are previous/next, s is play. See the header.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_WHEEL);
    nms->wheel = IPOD_CLASSIC_WHEEL(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, WHEEL_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_WHEEL_IRQ));

    /*
     * Key presses also wake the SoC from standby, through EIC GPIO 4: the
     * firmware arms that pin and the PMU interrupt (GPIO 0x7b) before it
     * sleeps. Waking through GPIO 4 resumes the user interface as it was;
     * waking through the PMU line makes the firmware treat it as a hold-switch
     * event and show the lock icon, so the wheel drives GPIO 4.
     */
    qdev_connect_gpio_out_named(dev, "wake", 0,
                                ipod_classic_eic_pin(nms->eic,
                                                     S5L8702_EIC_GPIO_WAKE));

    /*
     * Pins E2/E4 carry the wheel; the firmware parks them while the hold
     * switch is locked and in standby. See ipod_classic_gpio.h.
     */
    qdev_connect_gpio_out_named(gpio, "wheel-lines", 0,
                                qdev_get_gpio_in_named(dev, "lines", 0));

    /* The PMU's INT output, GPIO 0x7b; see ipod_classic_pmu.c. */
    qdev_connect_gpio_out_named(DEVICE(nms->pmu), "irq", 0,
                                ipod_classic_eic_pin(nms->eic,
                                                     S5L8702_EIC_GPIO_PMU));
    qdev_connect_gpio_out_named(DEVICE(nms->lcd), "sync", 0,
                                ipod_classic_eic_pin(nms->eic,
                                                     S5L8702_EIC_GPIO_LCD));

    /* The headphone jack and the headset controller; see their headers. */
    qdev_connect_gpio_out_named(gpio, "jack", 0,
                                ipod_classic_eic_pin(nms->eic,
                                                     S5L8702_EIC_GPIO_JACK));
    qdev_connect_gpio_out_named(DEVICE(nms->mikey), "irq", 0,
                                ipod_classic_eic_pin(nms->eic,
                                                     S5L8702_EIC_GPIO_MIKEY));

    /*
     * The USB OTG core (VIC 19) and its PHY. VBUS reaches both from the PMU's
     * USB power state; the usb-host chardev, when given, is the other end of
     * the cable. See ipod_classic_usb_otg.c.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_USB_OTG);
    if (nms->usb_host[0]) {
        Chardev *chr = qemu_chr_find(nms->usb_host);

        if (!chr) {
            error_report("usb-host: no chardev with id \"%s\"", nms->usb_host);
            exit(1);
        }
        qdev_prop_set_chr(dev, "chardev", chr);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, USBOTG_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_USB_FUNC_IRQ));
    nms->usb_otg = dev;
    dev = qdev_new(TYPE_IPOD_CLASSIC_USB_PHY);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, USBPHYS_MEM_BASE);
    nms->usb_phy = dev;
    qdev_connect_gpio_out_named(DEVICE(nms->pmu), "vbus", 0,
                                qemu_allocate_irq(ipod_classic_set_vbus,
                                                  nms, 0));

    /*
     * The I2S transmitter at 0x3CA00000, the audio data path. It was
     * create_unimplemented_device() until now, and that threw ~6144 PCM samples
     * per boot on the floor (the DMA target FIFO is +0x10) and made every
     * I2STXCOM readback zero, so the firmware could never confirm the
     * transmitter started. See ipod_classic_i2s.c.
     *
     * The window is 0x1000; the rest of the 1 MB block still falls to the io
     * floor. It is given DMAC0 so it can pace the audio DMA (hito 2).
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_I2S);
    nms->i2s = IPOD_CLASSIC_I2S(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, I2S_MEM_BASE);
    ipod_classic_i2s_set_dmac0(nms->i2s, dmac0);

    /*
     * The random number generator at 0x3C100000. See the long note above it:
     * the retailOS draws from this before it finishes bringing up storage, and
     * an unmapped block there is not a zero read but a spin with no timeout.
     */
    MemoryRegion *rng_mr = g_new(MemoryRegion, 1);
    memory_region_init_io(rng_mr, NULL, &ipod_classic_rng_ops,
                          g_new0(S5L8702RNGState, 1), "s5l8702.rng",
                          S5L8702_RNG_MEM_SIZE);
    memory_region_add_subregion(sysmem, S5L8702_RNG_MEM_BASE, rng_mr);

    /*
     * SM1 (0x38500000): the audio clock/stream engine. A stateful device that
     * models the run/power handshake the retailOS audio bring-up drives (block
     * identity, clock-ready, per-channel state machine, run latch). It was an
     * unimplemented zero window until the play path was found to hang on it; see
     * ipod_classic_sm1.c. Full 1 MB window so every
     * undecoded offset still reads 0 like the device it replaces.
     */
    /*
     * The SHA-1 block, over a stub that answers the rest of its 1 MB window.
     *
     * The retailOS checks digests with it. Without a working digest it ends in
     * its panic path (0x08021bec) and software-resets at 0x08322b10.
     *
     * SHA1_OFF=1 leaves only the stub, for comparing the two on one disk image.
     */
    create_unimplemented_device("s5l8702.sha1", SHA1_MEM_BASE, 0x100000);
    if (!getenv("SHA1_OFF")) {
        dev = qdev_new(TYPE_IPOD_CLASSIC_SHA1);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        memory_region_add_subregion_overlap(sysmem, SHA1_MEM_BASE,
                                            &IPOD_CLASSIC_SHA1(dev)->iomem, 1);
    }

    dev = qdev_new(TYPE_IPOD_CLASSIC_SM1);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, SM1_MEM_BASE);
    /* The engine's playback position tracks what the I2S clocks out. */
    ipod_classic_sm1_set_i2s(IPOD_CLASSIC_SM1(dev), nms->i2s);
    /*
     * The engine's interrupt, VIC0 line 18. Our IRQ map came from Rockbox's
     * s5l87xx.h, which has a GAP at 18 -- Rockbox decodes on the ARM and never
     * drives this engine, so it never needed the name. Apple's retailOS does:
     * it installs a handler at 0x08017378 for index 18, and that handler is the
     * only thing that signals the event its native render pump waits on. The
     * line is wired unconditionally; SM1 only raises it under SM1_IRQ=1.
     */
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_SM1_IRQ));

    /*
     * The audio data-path HLE. A no-op unless HLE_AUDIO_DATAPATH is set; when it
     * is, the host decodes the guest's own song (from the same disk image) and
     * feeds the PCM into DMAC0 channel 1 -- the channel that drains the audio
     * ping-pong to the I2S FIFO -- so the retailOS plays its real song through
     * its own I2S despite the MeCCA decode deadlock. See ipod_classic_hle_audio.c.
     * Default build is byte-identical.
     */
    ipod_classic_hle_audio_init(cpu, dmac0, nms->i2s);

    /* HLE "Now Playing" bootstrap: break the MeCCA decode
     * deadlock so the guest's own engine renders. No-op unless HLE_NP is set. */
    ipod_classic_hle_np_init(cpu);

    /* HLE "Now Playing" host overlay: a visible, controllable
     * player drawn over the framebuffer, driven by the data-path audio. No-op
     * unless HLE_NP_OVERLAY is set. */
    ipod_classic_np_overlay_init();

    /*
     * UART port 0, the dock connector's serial line. Ports 1 to 3 at
     * +0x4000, +0x8000 and +0xc000 fall through to the I/O floor.
     */
    dev = qdev_new(TYPE_IPOD_CLASSIC_UART);
    qdev_prop_set_chr(dev, "chardev", serial_hd(0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, UART0_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_UART0_IRQ));
    nms->uart0 = IPOD_CLASSIC_UART(dev);

    /* Video decoders, and the edge interrupt block their interrupts use. */
    dev = qdev_new(TYPE_IPOD_CLASSIC_VDEC);
    nms->vdec = IPOD_CLASSIC_VDEC(dev);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, H264_MEM_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, MPEG4_MEM_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, EDGEIC_MEM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       s5l8702_get_irq(nms, S5L8702_H264_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                       s5l8702_get_irq(nms, S5L8702_MPEG4_IRQ));

    for (size_t i = 0; i < ARRAY_SIZE(ipod_classic_unimplemented); i++) {
        create_unimplemented_device(ipod_classic_unimplemented[i].name,
                                    ipod_classic_unimplemented[i].base,
                                    ipod_classic_unimplemented[i].size);
    }

    /*
     * A floor under the whole peripheral window. The retailOS maps
     * 0x38000000..0x3fffffff as one 768 MB uncached identity range in the page
     * table it builds at 0x22004534, so a register we have not listed above is
     * not a harmless zero read: it is a data abort, taken through a handler
     * that lives in DRAM and will cascade. Priority -2000 puts it below the
     * per-block windows, which are themselves at -1000.
     */
    MemoryRegion *io_floor = g_new(MemoryRegion, 1);
    memory_region_init_io(io_floor, NULL, &ipod_classic_io_floor_ops, NULL,
                          "s5l8702.io", IO_WINDOW_SIZE);
    memory_region_add_subregion_overlap(sysmem, IO_WINDOW_BASE, io_floor,
                                        -2000);

    qemu_register_reset(ipod_classic_cpu_reset, nms);
}

static void ipod_classic_machine_class_init(ObjectClass *klass, void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);

    mc->desc = "Apple iPod classic (6th generation), S5L8702";
    mc->init = ipod_classic_machine_init;
    mc->reset = ipod_classic_machine_reset;
    mc->max_cpus = 1;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm926");
}

static const TypeInfo ipod_classic_machine_info = {
    .name          = TYPE_IPOD_CLASSIC_MACHINE,
    .parent        = TYPE_MACHINE,
    .instance_size = sizeof(IPodClassicMachineState),
    .class_size    = sizeof(IPodClassicMachineClass),
    .class_init    = ipod_classic_machine_class_init,
    .instance_init = ipod_classic_instance_init,
};

static void ipod_classic_machine_types(void)
{
    type_register_static(&ipod_classic_machine_info);
}

type_init(ipod_classic_machine_types)
