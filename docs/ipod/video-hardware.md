# iPod Video hardware

The `iPod-Video` machine models the PortalPlayer PP5022 of the 5th generation
iPod: two CPU cores and a Broadcom BCM2722 that drives the screen. The code is
in `hw/arm/ipod_video/` and `include/hw/arm/ipod_video/`.

Addresses and register names come from Rockbox's `firmware/export/pp5020.h` and
its iPod drivers. The DMA block at `0x60008000` and the VideoCore protocol come
from Apple's firmware.

## Memory

| Address | Contents |
|---|---|
| `0x00000000` | boot flash window; SDRAM or internal RAM after the firmware remaps it |
| `0x10000000` | 64 MB SDRAM; `osos` loads here |
| `0x20000000` | boot flash window after the remap |
| `0x40000000` | 128 KB internal RAM |

SDRAM ignores address bit 26, and bit 31 selects access without caching. The
same memory therefore also appears at `0x14000000`, `0x90000000` and
`0x94000000`. Apple's firmware uses all of them.

The boot flash window is empty except for the hardware revision at `0x405c`.

## Blocks

| Address | Block | Interrupt | File |
|---|---|---|---|
| `0x30000000` | Broadcom BCM2722 | | `ipod_video_bcm.c`, `ipod_video_vc.c` |
| `0x60000000` | processor ID | | `ipod_video.c` |
| `0x60004000` | interrupt controller, second bank at `+0x100` | | `ipod_video_intc.c` |
| `0x60005000` | timers | 0, 1 | `ipod_video.c` |
| `0x60006000` | clocks | | `ipod_video.c` |
| `0x60007000` | sleep and wake of both cores | | `ipod_video.c` |
| `0x60008000` | DMA, first block | 27 | `ipod_video_dma.c` |
| `0x6000a000` | DMA, second block | 26 | `ipod_video_dma.c` |
| `0x6000c000` | cache control | | `ipod_video.c` |
| `0x6000d000` | GPIO | | `ipod_video.c` |
| `0x70000000` | device control | | `ipod_video.c` |
| `0x70006000` | UART 0, 16550 | | `hw/char/serial.c` |
| `0x7000c000` | I2C | | `ipod_video_i2c.c` |
| `0x7000c100` | click wheel | 40 | `ipod_video.c` |
| `0xc3000000` | IDE | 23 | `ipod_video_ide.c` |
| `0xf0000000` | cache arrays, plain RAM | | `ipod_video.c` |
| `0xf000f000` | memory remap | | `ipod_video.c` |

Interrupt 30 reports that the second bank, 32 to 63, has a pending interrupt.
Apple's firmware reads the second bank only when 30 is set.

An NXP PCF50605 is on I2C at address `0x08`. The model has its registers, A/D
converter and clock. Charging, power-off, alarm and interrupts are missing
(`ipod_video_pcf50605.c`).

I2S, the core mailbox and USB have no model. The machine has no sound.

## Screen

The BCM2722 has its own processor. Rockbox writes pixels to its memory and
sends a command. Apple's firmware talks to the VideoCore software on it through
message rings. `ipod_video_vc.c` answers those messages on the host.

The model starts with that software already running. It repaints the whole
screen on each update.

## Start-up

The machine loads the whole `osos` image at `0x10000000` and starts at the
offset in `entry`. It writes a SysInfo block at `0x4001fe00` with its length,
the hardware ID, and the SDRAM size.

## Differences from the iPod

- The cores are ARM7TDMI on the iPod and ARM926 in the model.
- The click wheel always reports a finger on it after the first touch.
- GPIO inputs read as all ones and raise no interrupts.
- Timer count registers read as zero.
- DMA channels that wait for a peripheral request stay idle.
- The remap unit ignores its size mask and permissions.
- The interrupt controller has no priorities and no FIQ.

## Assumed values

| Value | Basis |
|---|---|
| 64 MB of SDRAM | Rockbox reports it on an iPod; Apple's default and iPodLinux say 32 MB |
| address of the SysInfo block | free memory next to the pointer that Apple's boot ROM leaves |
| I2C error code when no chip answers | placeholder |
