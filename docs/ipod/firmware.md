# Firmware

The repository contains no firmware. Take it from an iPod you own. Keep the
files, disk images and SysInfo blocks out of Git: `assets/` is ignored for
this purpose.

## RepriseOS on an iPod classic

An iPod with RepriseOS holds two decrypted files in `/Reprise/Firmware`:
`reprise.bin` and `loader.bin`. Copy them off the mounted iPod.

[`ipodvm`](../../tools/ipodvm/README.md) boots `reprise.bin` directly.
`run7g.sh` starts QEMU without `ipodvm` and needs the files split:

```sh
python3 tools/ipod_classic/reprise_split.py reprise.bin loader.bin assets/classic7g
```

| Output | Contents |
|---|---|
| `reprise-body.bin` | Apple's firmware with the RepriseOS patches, loaded at `0x08000000` |
| `reprise-payload.bin` | RepriseOS code and data |
| `sysinfo.bin` | the iPod's hardware ID, serial number, model and FireWire ID |

`sysinfo.bin` identifies the iPod. Keep it private.

Both scripts use the payload layout of RepriseOS for 2.0.5: `0xf0000` bytes at
`0x08b3c000`. `ipodvm` reads the layout from the RepriseOS source tree.

## Apple firmware for the iPod classic

An `.ipsw` file is a zip archive. Its `Firmware-*` file is the image of the
iPod's firmware partition, for example `Firmware-38.9.0.5` for version 2.0.5.
`fwtool.py` lists and extracts its images:

```sh
python3 tools/ipod_classic/fwtool.py list Firmware-38.9.0.5
python3 tools/ipod_classic/fwtool.py extract Firmware-38.9.0.5 assets/extracted
```

| Image | Contents |
|---|---|
| `osos` | the operating system, encrypted |
| `aupd` | the updater, encrypted |
| `rsrc` | a FAT16 volume with fonts and other resources |
| `hash` | filled in by the iPod |

The partition starts with a header that has `]ih[` at `0x100`. Each directory
entry gives an image's offset, length and load address. `osos` loads at
`0x08000000`. An `8702` header of `0x800` bytes comes before the image itself.

The key for `osos` is fused into the S5L8702 and cannot be read. The iPod
decrypts the image itself while it runs
[emCORE](https://freemyipod.org/wiki/EmCORE) release r859:

```sh
python3 tools/ipod_classic/emcore_s5l8702.py info
python3 tools/ipod_classic/emcore_s5l8702.py decrypt \
    assets/extracted/1_osos.payload assets/osos.bin
```

The number in the file name is the image's place in the directory. The tool
needs `pyusb`. It reads memory and the boot flash, and uses the
iPod's AES engine on a buffer in RAM. It has no command that writes to flash or
disk. Reading undocumented addresses can hang the iPod until it is reset with
Menu and Select.

`aupd` holds Apple's boot loader and the pictures of the start-up screens. Decrypt
it the same way to build a [boot flash](../../tools/ipodvm/README.md#start-up-screens).

A dump of your iPod's own boot flash holds its serial number. Its programs are
encrypted, so the machine cannot start from it.

The boot ROM cannot be read this way: the chip locks it after start-up. The
machine sets up the memory the boot ROM leaves behind. The `bootrom` property
takes an image if you have one.

## iPod Video

The firmware of this iPod is not encrypted. It is in a small partition at the
start of the disk. On Windows, `dump-firmware.ps1` copies the disk from its first
sector to the end of that partition. It opens the disk for reading only. Set
`-Output` to a path on your computer:

```powershell
powershell -ExecutionPolicy Bypass -File tools\ipod_video\dump-firmware.ps1 -Output C:\ipod\ipod-video-fw.bin
```

The dump starts with the partition table. The firmware partition follows at
sector 63. Cut the first 63 sectors off for `fwtool.py`, and give `osos` the name
`run.sh` expects:

```sh
dd if=ipod-video-fw.bin of=ipod-video-fwpart.bin bs=512 skip=63
python3 tools/ipod_classic/fwtool.py extract ipod-video-fwpart.bin assets/images-5g
mv assets/images-5g/0_osos.img assets/images-5g/osos_full.bin
```

`mkdisk.sh` takes the whole dump. Start the machine with:

```sh
tools/ipod_video/run.sh rockbox -drive if=ide,format=raw,file=assets/ipod-video-disk.img
tools/ipod_video/run.sh apple -drive if=ide,format=raw,file=assets/ipod-video-disk.img
```

Rockbox installs its bootloader behind Apple's code in the same image. The
directory entry holds its offset, and the `entry` property takes that value.
`run.sh` uses `0x735a00`. An iPod with another Rockbox version can have another
offset. `entry=0` starts Apple's firmware.
