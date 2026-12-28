# Dock accessories

Remotes, displays, FM transmitters and TV cables speak iAP over the dock's
serial line. `tools/ipodvm/accessory.py` plays them.
[ipodvm](../../tools/ipodvm/README.md#docks-and-headphones) has the commands. The
radio and the microphone are in [FM radio and microphones](radio-and-microphones.md).

Addresses and behaviour are those of firmware 2.0.5, from its disassembly and from
VMs. Most packets come from Rockbox.

## Packets

`FF 55 LENGTH LINGO COMMAND DATA CHECKSUM`. The bytes after `55` add up to 0. A
length of 0 is followed by a two-byte length. Commands of lingo 4 have two bytes.

| Lingo | Use | Handler |
|---|---|---|
| 0 | identify, authenticate, preferences | `0x08187e18` |
| 2 | buttons of a remote | `0x081e875c` |
| 3 | display: what plays, volume, shuffle | `0x081f3768` |
| 4 | Extended Interface: browse and play the library | `0x0819ea00` |
| 5 | FM transmitter | `0x081f6fe0` (events) |

`0x0815af58` creates the lingoes of a model from the table at `0x083ea5e0`.

## Remote: lingo 2

Command `00` holds one bit per button, in up to four bytes. The lowest bit of the
first byte is play/pause. The accessory repeats the packet while a button is held.
The iPod releases the button when the packets stop.

## Display: lingoes 3 and 4

`00 05` starts the Extended Interface. The iPod shows the attached screen. `00 06`
ends it, and playback pauses.

| Packet | Meaning | Answer |
|---|---|---|
| `03 0f` | position, length and state | `03 10` |
| `03 0c` | a setting: 4 is volume, 7 shuffle, 8 repeat | `03 0d` |
| `03 12` | text of a track: 5 is title, 2 artist, 3 album | `03 13` |
| `04 16` | go back to the whole library | `04 01` |
| `04 17` | go into an entry of a category | `04 01` |
| `04 18` | number of entries | `04 19` |
| `04 1a` | names of entries | `04 1b` for each |
| `04 28` | play the selection from a song | `04 01` |

The covers are RGB565 pictures. The largest is 320 by 320.

## FM transmitter: lingo 5

The iPod sends `05 02` when a song starts or continues. A VM showed no packet when
playback pauses.

## TV cable

`0x08185e18` marks the accessory as able to show video once it has authenticated.
TV Out needs that mark. Any authenticated dock accessory sets it.

The iPod then expects composite video. The cable names another signal with
`00 2b 08 N 00`: 1 is composite, 2 is S-video and 3 is component.

## Which IDs may use which lingo

An accessory names a device ID with `00 13`. The iPod refuses lingoes that
its table at `0x089d5290` (in RAM) does not allow for that ID.

| Device ID | Lingoes |
|---|---|
| `0100` to `010f` | 0-5, 7, 8 |
| `dddd` | 0-5, 7-10, 12 |

## Library loading

After a computer lets go of the iPod, it loads its library again. A dock that
enters the Extended Interface or sends `04 16` in that time crashes firmware 2.0.5.
VMs stopped in `0x081ac798`, which aborts without the cover provider, and in
`0x0829d030` with a null list.
