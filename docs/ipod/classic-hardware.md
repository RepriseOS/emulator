# iPod classic hardware

The `iPod-Classic` machine models the Samsung S5L8702 of the iPod classic: an
ARM926EJ-S with 64 MB of SDRAM and a 320 × 240 screen. The code is in
`hw/arm/ipod_classic/` and `include/hw/arm/ipod_classic/`. Register details are
in the comments of each file.

Most addresses and register names come from Rockbox's
`firmware/export/s5l87xx.h`. Rockbox does not use the display pipe and the audio
engine. Their registers come from Apple's firmware.

## Memory

| Address | Size | Contents |
|---|---|---|
| `0x00000000` | 128 KB | boot ROM if given, otherwise internal RAM 0 |
| `0x08000000` | 64 MB | SDRAM; `osos` loads here |
| `0x22000000` | 128 KB | internal RAM 0 |
| `0x22020000` | 128 KB | internal RAM 1 |
| `0x88000000` | 64 MB | SDRAM without caching |

## Modelled blocks

| Address | Block | Interrupt | File |
|---|---|---|---|
| `0x38000000` | SHA-1 | | `ipod_classic_sha1.c` |
| `0x38200000` | DMA controller 0, PL080 | 16 | `hw/dma/pl080.c` |
| `0x38300000` | LCD controller | 14 | `ipod_classic_lcd.c` |
| `0x38400000` | USB OTG, Synopsys DesignWare | 19 | `ipod_classic_usb_otg.c` |
| `0x38500000` | SM1 audio engine | 18 | `ipod_classic_sm1.c` |
| `0x38700000` | ATA controller | 29 | `ipod_classic_ata.c`, `ipod_classic_disk_timing.c` |
| `0x38900000` | display pipe: layers, gamma, colour | | `ipod_classic_disp.c` |
| `0x38B00000` | SDCI: the CE-ATA disk | 44 | `ipod_classic_sdci.c`, `ipod_classic_disk_timing.c` |
| `0x38C00000` | AES | | `ipod_classic_aes.c` |
| `0x38E00000`, `0x38E01000` | interrupt controllers, PL192 | | `hw/intc/pl192.c` |
| `0x38E02000` | edge interrupts of the video decoders | | `ipod_classic_vdec.c` |
| `0x39100000`, `0x39200000`, `0x39300000` | TV out: scaler, mixer, encoder | 30 | `ipod_classic_tvout.c` |
| `0x39600000` | MPEG-4 and JPEG decoder | 45 | `ipod_classic_vdec.c`, `ipod_classic_hle_video.c` |
| `0x39800000` | H.264 decoder | 35 | `ipod_classic_vdec.c`, `ipod_classic_hle_video.c` |
| `0x39900000` | DMA controller 1, PL080 | 17 | `hw/dma/pl080.c` |
| `0x39A00000` | external interrupts | 0 to 3, 31 to 33 | `ipod_classic_eic.c` |
| `0x3C100000` | random numbers | | `ipod_classic.c` |
| `0x3C200000` | click wheel | 23 | `ipod_classic_wheel.c` |
| `0x3C300000` | SPI 0 with the boot flash, an SST25VF080B; only with `-drive if=mtd` | | `ipod_classic_spi.c` |
| `0x3C400000` | USB PHY | | `ipod_classic_usb_phy.c` |
| `0x3C500000` | clocks | | `ipod_classic_clk.c` |
| `0x3C600000` | I2C 0 | 21 | `ipod_classic_i2c.c` |
| `0x3C700000` | timers | 7, 8 | `ipod_classic_timer.c` |
| `0x3CA00000` | I2S | | `ipod_classic_i2s.c` |
| `0x3CC00000` | UART 0, the dock serial line | 24 | `ipod_classic_uart.c` |
| `0x3CF00000` | GPIO | | `ipod_classic_gpio.c` |

Three chips sit on I2C 0:

| Address | Chip | File |
|---|---|---|
| `0x73` | NXP PCF50635: power, battery, clock and alarm, Hold switch, accessory detection | `ipod_classic_pmu.c` |
| `0x4a` | Cirrus Logic CS42L55 audio codec | `ipod_classic_cs42l55.c` |
| `0x39` | headset controller "Mikey"; it answers while a headset is in | `ipod_classic_mikey.c` |

## Blocks without a model

These addresses read as zero and ignore writes. `-d unimp` reports accesses. The
names come from Rockbox and the freemyipod wiki.

| Address | Block |
|---|---|
| `0x38100000` | memory interface |
| `0x38A00000`, `0x38A02000` | NAND controller and its error correction |
| `0x39000000`, `0x3F000000` | CalmADM2E audio DSP |
| `0x3CE00000`, `0x3D200000` | SPI 1 and 2 |
| `0x3C800000` | watchdog |
| `0x3C900000` | I2C 1 |
| `0x3CB00000` | S/PDIF |
| `0x3CD00000`, `0x3D400000` | I2S 1 and 2 |
| `0x3D100000` | chip ID |

UART ports 1 to 3 and the rest of `0x38000000` to `0x3FFFFFFF` also read as
zero.

Some placeholders in `ipod_classic.h` use the names Rockbox has for the older
S5L8700 and S5L8701: `spi0`, `adc`, `rtc`, `fmc`, `int`, `usb-hc` and `usb-fc`. The
clock and the battery converter of the iPod classic are in the PCF50635.

## Start-up

The machine starts in one of two ways.

### From the boot flash

An iPod classic keeps its boot loader and the pictures of the start-up screens in
a flash chip of 1 MB. The machine starts from an image of that chip:

1. The machine copies the program at `0x8000` to internal RAM 0 and starts it.
   Its header goes to internal RAM 1. The boot ROM does this on an iPod.
2. With RepriseOS this program is the Rockbox bootloader. It reads the keys,
   shows its messages and loads `reprise.bin` and `loader.bin` from the disk.
3. Apple's boot loader draws the Apple logo and starts the OS. It writes the
   SysInfo block from the values in the flash.

`ipodvm flash` builds an image, see
[Start-up screens](../../tools/ipodvm/README.md#start-up-screens).

| Address in the flash | Contents |
|---|---|
| `0x0` | SysCfg: serial number, hardware version, codec |
| `0x8000` | the first program, behind a header of `0x800` bytes |
| behind it, at the next multiple of `0x1000` | Apple's boot loader, when the first program is Rockbox |
| below `0xffe00` | disk mode, diagnostics and five pictures |
| `0xffe00` | directory of those files; an empty entry ends it |

- The programs have to be decrypted. The keys are inside the chip and the AES
  model does not have them. It copies data that needs such a key.
- `SHA1_ZERO=1` has to be set for images without a signature.
- Apple's boot loader calls functions of the boot ROM through a table at
  `0x20000020`. The machine provides the one that accepts an OS image. The ones
  for the USB recovery mode do nothing.
- A restart runs the whole start-up again. Internal RAM keeps its contents.
- The boot loader draws straight to the screen. The display pipe takes over when
  the OS shows its first screen.

### Directly

With `-kernel` the machine starts the OS without a boot loader. `bootrom=` is
mapped at 0. The parameters the boot ROM leaves at `0x2203FF00` hold a pointer
to a SysInfo block. The machine puts the block below that address:

| Offset | Field | Default |
|---|---|---|
| `0x38` | FireWire ID | 0 |
| `0x84` | hardware ID | `0x00130300` |
| `0x94` | region flags | 0 |
| `0xe0`, `0xe4` | SDRAM size and address | 64 MB at `0x08000000` |
| `0xe8` | internal RAM size | `0x40000` |
| `0x104` | audio codec | `0x4253`, the CS42L55 |
| `0x11c` | loader version | `0x01808003` |

Firmware 2.0.x restarts into the updater when the hardware ID is below
`0x00130300`. `sysinfo=` replaces the whole block.

## Audio

The audio engine takes compressed frames from the firmware and returns samples.
The model decodes the playing file with `ffmpeg` on the host and returns those
samples. The firmware then moves them through its own buffers, DMA and I2S to
the codec.

The model identifies the file from the disk reads of the firmware, in
`ipod_classic_hle_audio.c`. `ipod_classic_hle_np.c` and
`ipod_classic_np_overlay.c` are experiments for firmware 1.1.2.

## Video

The firmware reads a video from the disk and hands its frames to the decoder one
at a time. The model looks for the data of the frame in the video files on the
disk. `ffmpeg` decodes that file on the host, and the model writes the picture
to the memory the firmware chose. Guest time stops while the model waits for
`ffmpeg`.

- The picture comes from the file. A wrong reference frame or slice setting in
  the firmware does not show.
- A frame that is in none of the files leaves the picture unchanged.
- Songs and videos are looked for in the first 64 media files on the disk. A
  file that has been looked through stays in the computer's memory.
- H.264 and MPEG-4 Simple Profile work in `.m4v`, `.mp4` and `.mov` files.
  Protected videos do not.
- The registers were read from firmware 2.0.5 only.

The firmware changes the picture on the screen after a pulse from the LCD panel.
The model sends that pulse 60 times per second on GPIO `0x37`.

The boot loader decodes the Apple logo with the JPEG part of the MPEG-4 block, and the
OS the photos of contacts. The model computes those pictures itself, without `ffmpeg`.

## TV out

The scaler reads the picture of a video or a photo and stretches it over the TV.
The mixer puts windows with text over it. The encoder makes an NTSC or PAL
signal and interrupts once per field.

The model draws the result on a second screen with the device ID `tv`. The
screen exists while the encoder runs and `tv-cable` is on. It has 480 or 576
lines and the shape the signal asks for, 4:3 or 16:9.

Firmware 2.0.5 starts TV out when a video or a slideshow plays, TV Out is On and
an accessory has passed Apple's authentication. `ipodvm tv plug` plugs in such an
accessory and skips the signature check, see
[Dock accessories](dock-accessories.md#tv-cable).

The firmware clears the flag when an accessory leaves. A slideshow or video that
is playing keeps TV out running until it ends.

When Menu interrupts the fade between two photos, the firmware can leave TV out
running with a black picture. The next slideshow or video ends normally. Whether
an iPod does this is unknown.

TODO: interlacing, the fifth mixer window, and the encoder's filters.

## Timing

- Guest code runs at host speed unless `-icount mips=N` or `ipodvm launch --cpu
  ipod` paces it.
- `target/arm/tcg/cache_model.c` models the ARM926 caches and write buffer. It
  works with `-icount mips=N`.
- The LCD, audio decoding and video decoding take no guest CPU time.
- The disk answers at host speed unless a profile is set. See
  [Disk](options.md#disk).

## Assumed values

| Value | Basis |
|---|---|
| address of the SysInfo block | the firmware follows the pointer; the address the boot ROM uses is unknown |
| USB `GHWCFG` registers | Rockbox's driver and the S5L8720; not read from an iPod classic |
| `flash` disk profile | typical adapter figures |
| screen refresh | 60 Hz; not measured |
| time to decode a video frame | 1 ms; not measured |
| buttons held during start-up | the wheel reports them when the firmware asks; inferred from Rockbox's bootloader |
| display layer 4 | in front of all others; inferred from the debug bar of firmware 2.0.5 |
| colour order of MPEG-4 pictures | Cb before Cr; not measured |
| TV picture | no filter in the scaler, windows always above the video; not compared with a TV |
| hidden TV window | priority 0 hides a window, as in Samsung's later chips |
| headset controller | reading clears registers 5 and 6; identification after 60 ms |
| battery reading | raw value; Apple's scale is unknown |
