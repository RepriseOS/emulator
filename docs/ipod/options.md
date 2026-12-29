# Options

[`ipodvm launch`](../../tools/ipodvm/README.md) sets what a RepriseOS VM needs.
This page is for running QEMU directly and for debugging.

## iPod classic properties

Set these at start-up with `-M iPod-Classic,name=value`:

| Property | Default | Meaning |
|---|---|---|
| `sysinfo` | built-in block | a `0x120`-byte SysInfo block from an iPod |
| `bootrom` | none | an S5L8702 boot ROM image |
| `storage` | `ata` | the bus of the disk: `ata`, or `ce-ata` for the drive of the thick 2007 iPod classic |
| `semihosting` | on | print the firmware's diagnostics on stderr |
| `usb-host` | none | ID of a chardev for the USB host program |
| `cache-model` | on | charge cache misses as guest time, with `-icount mips=N` |
| `cache-*` | measured on an iPod | costs of the cache model in CPU cycles; they can also change while the VM runs |

`-M iPod-Classic,help` does not list them.

`-drive if=mtd,format=raw,file=flash.nor` attaches a boot flash of 1 MB. The
machine starts from it when there is no `-kernel` and no `bootrom`. See
[Start-up](classic-hardware.md#start-up).

Set these with QMP or the monitor while the VM runs, for example
`qom-set /machine hold true`. `-M` rejects them. The last column gives the way
to choose the value at start-up.

| Property | Default | Meaning | At start-up |
|---|---|---|---|
| `power` | `battery` | external power: `battery`, `usb` or `adapter` | `PMUCHARGER` |
| `battery` | 844 | raw battery reading, 0 to 1023 | `PMUBATT` |
| `accessory` | off | a dock accessory is plugged in | `PMUACCESSORY` |
| `accessory-id` | 500000 | the accessory's identify resistor in ohms | `PMUACCESSORY` |
| `tv-cable` | off | a TV is connected; the firmware learns of it from a dock accessory, see [TV out](classic-hardware.md#tv-out) | |
| `hold` | off | Hold switch | |
| `line-in` | `silence` | what plays into the dock's line-in, see [Audio inputs](#audio-inputs) | |
| `headset-mic` | `silence` | what the microphone in the headphone jack hears | |
| `headphones` | on | plain headphones are in the headphone jack | |
| `headset` | off | a headset with a microphone and a remote is in the headphone jack | |
| `headset-button` | `none` | the headset button held down: `none`, `center`, `up` or `down` | |
| `serial-rate` | 57600 | bit rate of the far end of the dock serial line | |
| `serial-format` | `8N1` | frame format of the far end | |
| `speed` | 1 | run the timers 1 to 64 times faster | |
| `cpu-mips` | from `-icount` | million instructions per second at 216 MHz | `-icount mips=N` |

`cpu-mips` can change only in a VM started with `-icount mips=N`.

These are for reading:

| Property | Meaning |
|---|---|
| `accessory-power` | the accessory supply and its voltage |
| `serial-line` | the UART settings of the firmware and byte counters |
| `tv-status` | the TV cable, signal and visible layers |
| `video-status` | codec and size of the last video frame, frames decoded, and frames without a picture |
| `cpu-hz` | the CPU clock the firmware has set |
| `insns` | instructions executed, with `-icount` |
| `cpu-late-ms` | time lost because the host was too slow, with `-icount align=on` |

### Disk

The ATA controller is the device `s5l8702.ata`. Its name contains a dot, so its
properties need the long form:

```sh
-global driver=s5l8702.ata,property=disk-profile,value=hdd
```

| Property | Meaning |
|---|---|
| `disk-profile` | `hdd`, `flash` or `instant`; `instant` is the default and finishes commands at host speed |
| `cmd-us`, `access-read-us`, `access-write-us` | fixed cost of a command in microseconds |
| `seek-t2t-us`, `seek-full-us`, `rpm`, `spinup-ms` | seeks, rotation and spin-up |
| `read-kbps`, `write-kbps`, `iface-kbps`, `readahead-kb` | transfer rates and read-ahead |
| `wake-ms`, `wake-status` | how long the drive reports this status after a controller reset |
| `wake-skip` | number of controller resets that pass without that delay |

The timing properties from `cmd-us` to `readahead-kb` need `disk-profile=hdd` or
`disk-profile=flash`.

With `storage=ce-ata` the disk is on the device `s5l8702.sdci`. It has the same
properties except the three `wake-` ones.

## iPod Video properties

| Property | Default | Meaning |
|---|---|---|
| `entry` | 0 | offset in the image where execution starts |
| `remap` | off | map DRAM at address 0 from reset, to run a Rockbox application image without its bootloader |
| `semihosting` | on | print the firmware's panic messages on stderr |

A `rockbox.ipod` file starts with an 8-byte header. Remove it before you load the
file with `remap=on`.

## Playback on the iPod classic

These environment variables give a RepriseOS VM working playback and correct
screens. `ipodvm` sets them.

| Variable | Effect |
|---|---|
| `SM1_IRQ=1` | the audio engine raises its interrupt when the firmware arms it; `2` raises it always |
| `SM1_SYNC=1` | the engine completes one frame for each frame the firmware hands over |
| `SM1_DECODE=1` | completed frames carry the decoded audio |
| `HLE_AUDIO_DATAPATH=1` | decode the playing song or video with `ffmpeg` on the host |
| `HLE_AUDIO_DISK=<image>` | the disk image to read the file from, the same one as in `-drive` |
| `AUDIOPACE=1` | drain the audio DMA at the sample rate |
| `DISP_ALPHA=1` | combine the display layers with their transparency |
| `SHA1_ZERO=1` | the SHA-1 block returns zeros, for libraries with an [empty signature](disks.md#library-signature) |

`ffmpeg` must be in `PATH`.

| Variable | Effect |
|---|---|
| `AUDIOWAV=<file>` | record the audio bus to a WAV file |
| `AUDIOJACKWAV=<file>` | record the headphone output, with the FM radio, to a WAV file |
| `AUDIOLIVE=1` | play the audio on the host; add `-audio sdl` on macOS or `-audio pa` on Linux |
| `AUDIOGAIN=<dB>` | gain added to the iPod's volume, at most full scale |
| `AUDIOGAIN=line` | the fixed level of the dock's line output |

### Audio inputs

`line-in` and `headset-mic` take one of these:

| Value | Sound |
|---|---|
| `silence` | nothing |
| `tone[,hz=1000][,db=-20][,beat=0][,noise=<dB>]` | a sine; `beat` swells it this many times per second |
| `noise[,db=-30]` | white noise |
| `wav[,db=0][,noise=<dB>],path=<file>` | a 16-bit PCM WAV file, repeated |
| `live[,db=0]` | the computer's microphone, with `AUDIOLIVE=1` |

## Start-up state

| Variable | Effect |
|---|---|
| `PMUCHARGER` | external power: unset for battery, `adapter`, any other value for USB |
| `PMUBATT=<n>` | raw battery reading |
| `PMUACCESSORY=<ohms>` | a dock accessory with this identify resistor |
| `IPOD_ATA_NO_LBA48=1` | the drive reports LBA28 only, like an iFlash adapter with a small card |

## Window

| Variable | Effect |
|---|---|
| `SCREENSHOT_DIR` | directory for screenshots taken with Cmd+S, default the working directory |
| `SCREENSHOT_NAME` | start of the file name, default `qemu` |

## Tracing

Traces go to stderr, where the firmware's own messages also appear.

| Variable | Traces |
|---|---|
| `ATATRACE=1` | ATA register accesses and the time of each command; `2` adds timestamps |
| `SDCITRACE=1` | MMC commands and ATA commands of a CE-ATA disk |
| `ATALBA=1` | sectors read from a disk on the ATA bus; `2` prints every read; `ATALBA_LO` and `ATALBA_HI` give a byte range to watch |
| `CODECTRACE=1` | audio codec registers |
| `DISPTRACE=1` | display pipe |
| `LCDTRACE=1` | LCD controller |
| `DMATRACE=1` | DMA controllers |
| `GPIOTRACE=1` | GPIO |
| `I2CTRACE=1` | I2C transfers and missing devices; `2` adds the data bytes |
| `I2STRACE=1`, `I2SCOUNT=1` | I2S accesses, or their number |
| `MIKEYTRACE=1` | headset controller registers |
| `PMUTRACE=1` | power management registers |
| `SHA1TRACE=1` | the first 24 SHA-1 operations |
| `SM1TRACE=1`, `SM1HI=1` | audio engine registers, or writes above its first 4 KB |
| `TIMERTRACE=1` | timer rates |
| `TVTRACE=1` | TV out registers |
| `VDECTRACE=1` | video decoder registers and the file and frame of each picture |
| `WHEELTRACE=1`, `WHEELTRACE=2` | click wheel totals, or every event |
| `HLE_AUDIO_TRACE=1`, `HLE_AUDIO_TRACE=2` | host decoding, with disk reads at 2 |

`-d unimp,guest_errors` reports accesses to hardware that is not modelled.

## Experiments

These switches change the models for investigation.

| Variable | Effect |
|---|---|
| `SHA1_OFF=1` | remove the SHA-1 block |
| `LCD_FRAME_IRQ=1` | the LCD controller signals the end of a frame |
| `HLE_AUDIO_TRACK=<n>`, `HLE_AUDIO_MAX_SECONDS=<n>` | decode this track, or this much of it |
| `HLE_AUDIO_SUSTAIN=1` | block the firmware 1.1.2 reboot during host playback |
| `HLE_NP=1`, `HLE_NP_*` | drive the firmware 1.1.2 decoder from the emulator |
| `HLE_NP_OVERLAY=1` | draw a player over the screen for firmware 1.1.2 |
| `SM1_SLOTS=1`, `SM1_NSLOTS`, `SM1_FEED_OFF=1`, `SM1_FRAME_BIT=1`, `SM1_POS`, `SM1_IRQ_EVERY` | audio engine behaviour |
| `IRAMSPILL=<bytes>` | add RAM behind the internal RAM |
| `IPOD_WHEEL_STEP`, `IPOD_WHEEL_TICK_MS`, `IPOD_WHEEL_UNTOUCH_MS`, `IPOD_WHEEL_BTN_DWELL_MS`, `IPOD_WHEEL_ACK_TIMEOUT_MS`, `IPOD_WHEEL_STATE_BLOCK` | click wheel timing |

The wheel model waits until the firmware has read each event. It looks this up
at an address of firmware 2.0.5. Set `IPOD_WHEEL_STATE_BLOCK=0` for other
firmware.
