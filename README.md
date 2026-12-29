# RepriseOS Emulator

An iPod emulator for developing and testing [RepriseOS](https://github.com/RepriseOS/repriseos). It is [QEMU](https://www.qemu.org) 8.2.0 with two added machines that boot firmware taken from real iPods.

<img src="docs/ipod/images/now-playing.png" width="480" alt="The Now Playing screen of an emulated iPod classic with a track from a synthetic library">

| Machine | iPod | Boots |
|---|---|---|
| `iPod-Classic` | iPod classic, Samsung S5L8702 | RepriseOS and Apple firmware 2.0.5, with music playback, USB disk mode, standby, dock accessories, FM radio and microphones |
| `iPod-Video` | iPod 5th generation, PortalPlayer PP5022 | Rockbox and Apple's firmware up to their menus, without sound |

This repository contains no Apple firmware. You need [files from your own iPod](docs/ipod/firmware.md).

| Path | Contents |
|---|---|
| `hw/arm/ipod_classic/`, `hw/arm/ipod_video/` | the machines and their devices |
| `target/arm/tcg/cache_model.c` | the CPU cache model of the iPod classic |
| `contrib/plugins/` | `funcprof`, a function and heap profiler, and `pctrace`, a call tracer |
| `tools/ipodvm/` | command line tool and MCP server that launch, drive, debug and profile VMs |
| `tools/ipod_classic/`, `tools/ipod_video/`, `tools/ipod-library/` | firmware, disk image and music library tools |
| `docs/ipod/` | documentation of the iPod machines |

The rest is QEMU with small changes for these machines.

## Build

Install the dependencies on macOS:

```sh
brew install glib pixman sdl2 libpng ninja pkgconf python@3.13 dosfstools mtools ffmpeg
python3.13 -m venv .venv
```

Or on Ubuntu:

```sh
sudo apt install build-essential git libsdl2-dev libglib2.0-dev libpixman-1-dev \
    libpng-dev ninja-build pkg-config python3-venv dosfstools mtools ffmpeg
python3 -m venv .venv
```

Then build QEMU and its plugins:

```sh
.venv/bin/python -m pip install distlib
mkdir -p build && cd build
../configure --python="$PWD/../.venv/bin/python" --target-list=arm-softmmu \
    --enable-sdl --enable-png --disable-cocoa --disable-coreaudio --disable-vmnet \
    --disable-capstone --disable-slirp --disable-werror --disable-docs
ninja qemu-system-arm
make -C contrib/plugins
```

## Quick start

Copy `reprise.bin` from `/Reprise/Firmware` on an iPod with RepriseOS, and prepare a [disk image](docs/ipod/disks.md). Run `launch` in a RepriseOS source tree of the same version:

```sh
alias ipodvm="python3 /path/to/emulator/tools/ipodvm/ipodvm.py"
ipodvm launch --firmware reprise.bin --disk library.img
ipodvm goto Music/Songs
ipodvm screen
ipodvm quit
```

`launch` opens a window. The VM works on a copy of the disk image.

| Input in the window | iPod |
|---|---|
| `q` / `e`, scroll wheel | click wheel |
| Enter, left mouse button | Select |
| `w`, right mouse button | Menu |
| `a` / `d` | previous / next |
| `s` | Play/Pause |
| Cmd+S, or Super+S on Linux | save a screenshot on the computer |

The mouse works on the iPod classic only.

## Limits

- FFmpeg decodes the music and videos on the computer. A VM does not test the iPod's own decoders.
- Code runs at the speed of the computer. `ipodvm launch --cpu ipod` runs it at the speed of an iPod classic.
- The boot ROM and NAND flash of the iPod classic have no model. The keys inside its chip are unknown, so firmware has to be decrypted.

Test audio, power use and timing on an iPod before a release.

## Documentation

| Page | Contents |
|---|---|
| [iPod documentation](docs/ipod/README.md) | firmware, disks, options, testing and hardware |
| [ipodvm](tools/ipodvm/README.md) | all commands, the MCP server and the profiler |
| [Synthetic libraries](tools/ipod-library/README.md) | generating large music libraries |
| [STYLE.md](STYLE.md) | rules for code, documentation and commits |
| [QEMU documentation](https://www.qemu.org/docs/master/) | QEMU itself |

## Credits

- [David Montero Crespo](https://github.com/davidmonterocrespo24/qemu-ipod-classic) created the iPod classic and iPod Video machines.
- [Micaela Angeli](https://github.com/mica-angeli/qemu-ipod-classic) added firmware 2.0.5, RepriseOS and music playback.
- [Joel Heaps](https://github.com/joelheaps/qemu-ipod-classic) added the click wheel queue and mouse input.
- [Martijn de Vos](https://github.com/devos50/qemu-ios) wrote QEMU-iOS, the iPod touch emulator this project grew from.
- [FFmpeg](https://ffmpeg.org) decodes the music and videos that a VM plays.
- [Rockbox](https://www.rockbox.org), [freemyipod](https://freemyipod.org) and iPodLinux documented the hardware.

[NOTICE](NOTICE) lists all sources.

## License

QEMU as a whole is GPL-2.0. The files added for the iPods are GPL-2.0-or-later. See [LICENSE](LICENSE), [COPYING](COPYING) and [NOTICE](NOTICE).
