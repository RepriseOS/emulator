# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot flash images for iPod classic VMs, and the disk changes a start needs.

The image is built from Apple's decrypted updater (`aupd`), which carries the
boot loader and the pictures of the start-up screens. The machine takes images
as they are, so everything in the flash is plaintext with empty signatures.

The flash layout is based on Rockbox's norboot-target.h and crypto-s5l8702.h by
Michael Sparmann. The header of a Rockbox file is based on its tools/scramble.c
by Björn Stenberg. The directory of pictures and the SysCfg block were read from
Apple's 2.0.5 loader.
"""
from pathlib import Path
import struct

FLASH_SIZE = 0x100000
SYSCFG_SIZE = 0x2000
LOADER = 0x8000                 # the first program, behind an image header
LOADER_BYTES = 0x1f800          # Apple's loader for 2.0.x
ALIGNMENT = 0x1000              # of a second program behind the first
DIRECTORY = 0xffe00
ENTRY = 40                      # bytes per directory entry
FILE_HEADER = 0x200
IMAGE_HEADER = 0x800
IMAGE_MAGIC = b'87021.0'
PLAINTEXT = 2                   # image type
# Firmware 2.0.5 wants this hardware version or a later one. The codec is the
# CS42L55. The machine's own SysInfo block has the same two values.
HARDWARE_VERSION, CODEC = 0x00130300, 0x4253


class FlashError(Exception):
    pass


def image(body):
    """`body` as a plaintext image without a signature."""
    header = bytearray(IMAGE_HEADER)
    header[:8] = IMAGE_MAGIC + bytes([PLAINTEXT])
    struct.pack_into('<II', header, 8, 0, len(body))
    return bytes(header) + body


def without_header(data):
    return data[IMAGE_HEADER:] if data[:7] == IMAGE_MAGIC else data


def syscfg():
    """A SysCfg block without the identity of any iPod."""
    entries = [(b'SrNm', b'EMULATOR'),
               (b'FwId', b''),
               (b'HwVr', struct.pack('<II', 0, HARDWARE_VERSION)),
               (b'Codc', struct.pack('<I', CODEC)),
               (b'Regn', b'')]
    block = struct.pack('<4s5I', b'gfCS', 24 + 20 * len(entries), SYSCFG_SIZE, 0x10001, 0,
                        len(entries))
    for tag, value in entries:
        block += tag[::-1] + value.ljust(16, b'\0')
    return block


def rockbox_body(path):
    """The program in a Rockbox `.ipod` file, checked against its checksum."""
    data = Path(path).read_bytes()
    body = data[8:]
    if data[4:8] != b'ip6g' or (sum(body) + 71) & 0xffffffff != struct.unpack('>I', data[:4])[0]:
        raise FlashError(f'{path} is not a Rockbox bootloader for the iPod classic')
    return body + bytes(-len(body) % 16)


def build(updater, out, bootloader=None):
    """Write a boot flash image to `out` and describe it."""
    out = Path(out).expanduser().resolve()
    if out in [Path(p).expanduser().resolve() for p in (updater, bootloader) if p]:
        raise FlashError('the output must differ from the input files')
    source = without_header(Path(updater).expanduser().read_bytes())
    # The updater holds the flash contents in one piece, directory last.
    base = source.rfind(b'hslfksid') - DIRECTORY
    if base < 0 or len(source) < base + FLASH_SIZE - 0x200 + ENTRY:
        raise FlashError(f'{updater} is not a decrypted updater of firmware 2.0.x')
    loader = source[base + LOADER:base + LOADER + LOADER_BYTES]
    if loader[3] != 0xea:       # a branch in the reset vector
        raise FlashError(f'{updater}: no boot loader found')

    flash = bytearray(b'\xff' * FLASH_SIZE)
    block = syscfg()
    flash[:len(block)] = block
    programs = [('rockbox', rockbox_body(bootloader))] if bootloader else []
    programs.append(('apple', loader))
    at, files = LOADER, []
    for name, body in programs:
        data = image(body)
        flash[at:at + len(data)] = data
        files.append({'name': name, 'offset': at, 'length': len(data)})
        at += -(-len(data) // ALIGNMENT) * ALIGNMENT

    # An empty entry ends the directory.
    flash[DIRECTORY:FLASH_SIZE] = bytes(FLASH_SIZE - DIRECTORY)
    end = DIRECTORY
    for index in range((FLASH_SIZE - DIRECTORY) // ENTRY):
        place = base + DIRECTORY + index * ENTRY
        entry = bytearray(source[place:place + ENTRY])
        if entry[:4] != b'hslf':
            break
        offset, length = struct.unpack_from('<II', entry, 12)
        body = source[base + offset + FILE_HEADER:base + offset + FILE_HEADER + length]
        body += bytes(-length % 16)
        # The files go down from the directory. The updater packs them without a
        # gap, so each one starts below the one before it.
        offset = min(offset, end - FILE_HEADER - len(body)) & ~0x3f
        end = offset
        header = bytearray(FILE_HEADER)
        struct.pack_into('<5I', header, 4, 2, 2, 0x10, 0, len(body))
        if offset < at:
            raise FlashError('the programs overlap the start-up pictures')
        flash[offset:offset + FILE_HEADER + len(body)] = header + body
        struct.pack_into('<I', entry, 12, offset)
        flash[DIRECTORY + index * ENTRY:DIRECTORY + (index + 1) * ENTRY] = entry
        files.append({'name': bytes(entry[4:8][::-1]).decode(), 'offset': offset,
                      'length': length})
    out.write_bytes(flash)
    return {'flash': str(out), 'files': files}


def has_bootloader(path):
    """Whether a program comes before Apple's loader in this flash image."""
    with open(path, 'rb') as f:
        f.seek(LOADER)
        header = f.read(16)
    if len(header) < 16 or header[:7] != IMAGE_MAGIC:
        raise FlashError(f'{path} is not a boot flash image')
    if header[7] != PLAINTEXT:
        raise FlashError(f'{path} is encrypted; make one with `ipodvm flash`')
    return struct.unpack_from('<I', header, 12)[0] != LOADER_BYTES


def plain_firmware(path):
    """The `osos` in a file as a plaintext image, with or without a header."""
    data = Path(path).expanduser().read_bytes()
    if data[3:4] == b'\xea':    # a branch in the reset vector: no header
        data = image(data)
    if data[:8] != IMAGE_MAGIC + bytes([PLAINTEXT]):
        raise FlashError(f'{path} is not a decrypted firmware image')
    return data[:IMAGE_HEADER + struct.unpack_from('<I', data, 12)[0]]


def firmware_place(disk, data):
    """Where `data` goes on the firmware partition of `disk`.

    Returns the offset on the disk, the offset of the partition's directory and
    the directory with the entry changed.
    """
    with open(disk, 'rb') as f:
        mbr = f.read(512)
        first, sectors = struct.unpack_from('<II', mbr, 0x1be + 8)
        for sector in (4096, 512):
            f.seek(first * sector)
            header = f.read(0x200)
            if header[0x100:0x104] == b']ih[':
                break
        else:
            raise FlashError(f'{disk}: no firmware partition found')
        start = first * sector
        directory = start + struct.unpack_from('<I', header, 0x104)[0] + sector
        f.seek(directory)
        table = bytearray(f.read(ENTRY * 16))
    entries = {bytes(table[i + 4:i + 8][::-1]): i for i in range(0, len(table), ENTRY)
               if table[i:i + 4] == b'!ATA'}
    if b'osos' not in entries:
        raise FlashError(f'{disk}: no osos on the firmware partition')
    at = entries[b'osos']
    offsets = [struct.unpack_from('<I', table, i + 12)[0] for i in entries.values()]
    offset, = struct.unpack_from('<I', table, at + 12)
    if len(data) > min([o for o in offsets if o > offset] + [sectors * sector]) - offset:
        raise FlashError('the firmware is too large for the firmware partition')
    struct.pack_into('<I', table, at + 16, len(data) - IMAGE_HEADER)
    if b'aupd' in entries:
        struct.pack_into('<H', table, entries[b'aupd'] + 8, 1)
    return start + offset, directory, table


def install_firmware(disk, firmware):
    """Put a plaintext `osos` on the firmware partition of `disk`.

    The updater on the partition is marked as done, so that Apple's loader
    starts the OS.
    """
    data = plain_firmware(firmware)
    offset, directory, table = firmware_place(disk, data)
    with open(disk, 'r+b') as f:
        f.seek(offset)
        f.write(data)
        f.seek(directory)
        f.write(table)
