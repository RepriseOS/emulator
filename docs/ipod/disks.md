# Disks and libraries

Both machines take a raw disk image:

```sh
-drive if=ide,format=raw,file=/path/disk.img -snapshot
```

`-snapshot` leaves the image unchanged.

## iPod classic

The firmware reads the partition table and partitions in blocks of 4096 bytes.

| Partition | Contents |
|---|---|
| 1 | the firmware partition from the `.ipsw`, with the fonts the interface needs |
| 2 | a FAT32 volume with the music library and `/Reprise` |

Apple's interface shows no picture without a disk because its fonts are on the
firmware partition.

`mkdisk6g4k.py` joins the two parts:

```sh
truncate -s 256M fat32.img
mkfs.vfat -F 32 -n IPOD fat32.img
python3 tools/ipod_classic/mkdisk6g4k.py disk.img Firmware-38.9.0.5 fat32.img
```

`ipodvm disk` clones an existing image and adds files to it. See
[Test disks](../../tools/ipodvm/README.md#test-disks).

### CE-ATA

The thick 2007 iPod classic with 160 GB has a CE-ATA disk. `ipodvm launch
--drive ce-ata` or `-M iPod-Classic,storage=ce-ata` puts the image on that bus.
Apple's firmware boots from the same images on both buses.

Rockbox needs a data volume with 4096-byte sectors on CE-ATA. `mkfs.vfat -S 4096`
and `newfs_msdos -S 4096` create one. With 512-byte sectors Rockbox shows "No
partition found".

### FAT32 marker

Firmware 2.0.5 accepts the data volume when the text `FAT` is at offset `0x34`
or `0x2b` of its boot sector. `mkfs.vfat` and `newfs_msdos` leave both empty,
and Music then shows "No Music". `mkdisk6g4k.py` and `mkimage.py` write the
marker at `0x34`.

## Music

The iPod plays the tracks listed in `iPod_Control/iTunes/iTunesDB`. Audio files
without a database entry do not appear.

| Tool | Use |
|---|---|
| [`mkmusic.sh`](../../tools/ipod_classic/mkmusic.sh) | a disk with your own audio files, through libgpod |
| [`synthlib.py`](../../tools/ipod-library/README.md) | synthetic libraries with covers, up to tens of thousands of tracks |

### Library signature

The firmware checks a signature in the iTunesDB, `hash58`. It is an HMAC-SHA1
keyed with the iPod's FireWire ID. There are two ways to pass the check:

| Library | Machine |
|---|---|
| signed for the FireWire ID in a SysInfo block | `sysinfo=` with that block, `SHA1_ZERO` unset |
| `hash58` filled with zeros | `SHA1_ZERO=1` |

`SHA1_ZERO=1` makes the SHA-1 block return zeros, so the expected signature is
also zero. `ipodvm` sets it. `synthlib.py` and `mkdisk6g4k.py` write the zeros.
`KEEP_HASH58=1` makes `mkdisk6g4k.py` keep the signature, and `mkmusic.sh` keeps
it unless `BLANK_HASH58=1` is set.

The FireWire ID is at `0x38` of the SysInfo block, least significant byte
first.

## iPod Video

`mkdisk.sh` appends a FAT32 volume to the dumped firmware area and adjusts the
partition table:

```sh
tools/ipod_video/mkdisk.sh ipod-video-fw.bin /path/to/.rockbox assets/ipod-video-disk.img 256
```

It needs dosfstools and mtools.
