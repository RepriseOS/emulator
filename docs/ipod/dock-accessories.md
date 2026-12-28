# Dock accessories

Remotes, displays, speakers, FM transmitters and TV cables speak iAP over the dock's
serial line. `tools/ipodvm/accessory.py` plays them. A car speaks it over USB, played
by `tools/ipodvm/headunit.py`.
[ipodvm](../../tools/ipodvm/README.md#docks-and-headphones) has the commands. The
radio and the microphone are in [FM radio and microphones](radio-and-microphones.md).

Addresses and behaviour are those of firmware 2.0.5, from its disassembly and from
VMs. Most packets come from Rockbox. Those of lingoes 8 and 12 come from
[RepriseOS/reversing](https://github.com/RepriseOS/reversing).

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
| 8 | speakers with tone presets | `0x081d82c8` |
| 10 | digital audio over USB | `0x081e7aec` |
| 12 | files on the iPod, song tags | `0x0818ade0` |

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

## Speakers: lingo 8

The Speakers row of the main menu appears once the iPod has the names of all presets.

| From the iPod | Meaning | Answer |
|---|---|---|
| `08 04` | number of presets | `08 05`: count |
| `08 01` | current preset | `08 02`: index |
| `08 06` | name of a preset: index | `08 07`: index, text, `00` |
| `08 03` | choose a preset: index | `08 00`: status, `03` |

Tone Control lists the names, and a choice sends `08 03`. Backlight is a setting of
the iPod. The speakers hear nothing about it.

## Song tags: lingo 12

Numbers are big-endian. The radio starts a tag. The iPod has no button for it.

| From the radio | Meaning | Answer |
|---|---|---|
| `0c 12 01` | new tag file | `0c 04`: handle |
| `0c 07` | u32 offset, handle, up to 500 bytes | `0c 00`: status, `07`, handle |
| `0c 08` | handle: the file is complete | `0c 00`: status, `08`, handle |

The iPod stores `<number>.plist` as it came and signs it in `<number>.p7`. It does
not read the text. The keys that the emulated radio writes are a guess.

## Which IDs may use which lingo

A USB or dock accessory names a device ID with `00 13`. The iPod refuses lingoes that
its table at `0x089d5290` (in RAM) does not allow for that ID.

| Device ID | Lingoes |
|---|---|
| `0100` to `010f` | 0-5, 7, 8 |
| `0110` and up | 0-5, 10 |
| `dddd` | 0-5, 7-10, 12 |

## USB

An iPod without disk mode offers a second USB configuration with a HID interface and
an audio interface. iAP packets travel as HID reports. The iPod leaves out their
leading `FF`. Reports to the iPod use SET_REPORT, and those from it arrive on endpoint
`83`. A cover comes in reports longer than one transfer.

Digital audio is lingo 10:

1. The iPod asks for sample rates with `0a 02`.
2. The car answers `0a 03` with a list of u32 rates. 32000, 44100 and 48000 must be in it.
3. The iPod names the rate with `0a 04`, and the car answers `0a 00 00 04`.
4. The car selects the streaming interface and sets the rate of endpoint `81`.

iAP2 starts with `FF 55 02 00 EE 10` on the same reports. The firmware does not know
it. The iAP2 Accessories extension answers it.

## Library loading

After a computer lets go of the iPod, it loads its library again. A dock or a car that
enters the Extended Interface or sends `04 16` in that time crashes firmware 2.0.5.
VMs stopped in `0x081ac798`, which aborts without the cover provider, and in
`0x0829d030` with a null list.
