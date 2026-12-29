# ipodvm

Launch, drive, read, navigate and profile emulated iPod classic VMs, from a
shell or as MCP tools. `launch` boots a RepriseOS image with the
[playback settings](../../docs/ipod/options.md#playback-on-the-ipod-classic); the other
commands work with whatever firmware the VM runs. Each command is a one-shot
QMP client; there is no interactive control shell.

```sh
alias ipodvm="python3 $PWD/tools/ipodvm/ipodvm.py"    # from this repository
ipodvm disk --base /path/library.img --out /tmp/x/disk.img --themes build/x/themes
ipodvm launch --firmware build/x/reprise.bin --disk /tmp/x/disk.img
ipodvm goto "Settings/Theme"
ipodvm screen
```

Requirements: Python 3 (standard library only), the QEMU build in `build/`
and mtools for `disk`. Add `--json` to any command for machine-readable
output.

| File | Contents |
| --- | --- |
| `bootflash.py` | boot flash images and Apple firmware on a test disk |
| `core.py` | QMP, launch, input, screenshots, test disks, profiler control |
| `screen.py` | screen reading and `goto` navigation |
| `ipodvm.py` | command line |
| `mcp_server.py` | MCP server (stdio) |
| `heap-hooks-2.0.5.txt` | stock 2.0.5 allocator hooks for `launch --heap` |

## Test disks

`disk` clones `--base` (an APFS clone, instant) and installs every `.bin`
under `--themes`, which mirrors the device's `/themes` tree
(`classic/default.bin`, `classic/dark.bin`, `<id>/theme.bin`, …). Existing
packs on the clone are removed first unless `--keep-themes`: packs built for
another catalog are rejected by the firmware, which then hides the Theme menu.
The FAT32 volume offset is found from the MBR (iPod disks use 4 KiB sectors).

## Runs

Each VM lives in `/tmp/ipodvm/<name>/` (default name `vm`, select with `-n`).
The short path keeps `qmp.sock` and `gdb.sock` under macOS's 104-byte Unix
socket limit. The directory holds `launch.json` (command, environment,
firmware SHA-256, disk, layout), `qemu.log`, `shots/`, profiler output and,
with `--record-audio`, `audio.wav`. The disk is an APFS clone of `--disk`, so
`--disk` is never written, and QEMU runs with `-snapshot`, so the clone is not
written either.
`--persist` drops `-snapshot`: guest writes then reach the run's `disk.img`,
which can be inspected with mtools after `quit`. Launching a name again
replaces its stopped run directory, including screenshots, profiles and the
disk clone. Screen reads go through one scratch screendump per client
(`.frame-<pid>.ppm`), deleted after each read; only `shots/` keeps images.

`prune` deletes stopped run directories launched more than `--days` ago
(default 7), or the stopped runs named on the command line; `--dry-run` only
reports. Running VMs are kept. It reports the space each run holds on its own:
`disk.img` is an APFS clone that shares its blocks with `--disk`, so `du`
overstates what deleting a run frees (about 10 MiB per run, mostly the
firmware copies). Blocks an APFS snapshot still references, such as a Time
Machine local snapshot, count as shared.

Run `launch` from the firmware repository (or pass `--layout`): the payload
offset and load address come from its `core/apple/native/layout.h`. `launch`
returns once the screen has been non-black and unchanged across two polls
5 s apart (normally Language or the main menu, 45–75 s after start) and leaves
the guest running (`--pause` pauses it, `--no-wait` returns immediately).

`--power` sets the external power the PMU reports: `adapter` (default),
`usb` or `battery`. On the adapter the firmware idles on the Charging screen;
on USB or battery it enters standby after about two minutes idle.
`power adapter|usb|battery` plugs in or unplugs power on a running VM (QMP
`qom-set /machine power`). The PMU raises its plug interrupt, so the firmware
reacts at once: unplugging the adapter leaves the Charging screen, and
plugging in wakes it from standby. `status` reports the current value.

`usb plug|unplug|eject|play|silence|status|read|write` is a USB cable to a computer. `usb
plug` turns VBUS on, then a host on the run's `usb.sock` resets and enumerates
the iPod and mounts it the way macOS does (INQUIRY, TEST UNIT READY until the
iPod hands over its volume, READ CAPACITY, PREVENT MEDIUM REMOVAL, a read of
block 0). That starts disk mode: playback stops and the Connected screen comes
up. `--no-mount` stops after SET_CONFIGURATION, `--charge-only` is VBUS alone,
same as `power usb`: the firmware brings up its USB controller and waits for a
host that never resets the bus. `usb eject` sends a Finder eject (SYNCHRONIZE
CACHE, ALLOW MEDIUM REMOVAL, START STOP UNIT with LoEj), and the iPod shows OK
to Disconnect while it reloads the library. `usb unplug` pulls the cable and
restores the power from before the plug (battery when the VM started on USB
power). `usb read LBA [COUNT] [--out FILE]` and `usb write LBA FILE` (relative
paths from the current directory) move 4096-byte blocks of the data partition,
which is all the iPod exposes over USB (block 0 is the FAT boot sector). While
mounted the host polls TEST UNIT READY every 2 s like macOS. The host runs as
a small daemon per VM (`usbhost.py`, log in the run's `usbhost.log`); the OTG
model and its protocol are in `hw/arm/ipod_classic/ipod_classic_usb_otg.c`.

`serial plug [--rate N] [--format 8N1] [--id OHMS]`, `serial unplug` and
`serial status` are a serial accessory on the dock connector. `serial plug` sets the far end's line
and then plugs the accessory in. The PMU reports EXTON3 low and the identify
resistor on ADCIN1 (default 500000 ohms, accessory id 13). `serial unplug`
takes it out and drops the bytes queued in the UART model; bytes still in the
socket follow. `serial status` shows the accessory, its 3.3 V supply (HCLDO)
and the UART as the guest programmed it: rate, format, autobaud and byte
counters. With `--rate`, `--format` or `--id`, `plug` and `status` change those
first. They stay until changed, and the iPod reads the resistor when an
accessory goes in. A device without a resistor needs no `serial plug`: its
bytes reach the UART either way. The QMP properties are `accessory`,
`accessory-id`, `accessory-power`, `serial-rate`, `serial-format` and
`serial-line` on `/machine`. `PMUACCESSORY=OHMS` plugs one in at start-up.

The bytes go through the run's `serial.sock`. A socket has no rate, so the far
end states its rate and format first (default 57600 8N1). The UART model sends
host bytes at that rate and samples them at the rate and format the guest
programmed. A mismatch gives other bytes and framing, parity or break errors,
as on hardware. Autobaud measures the first low pulse at the far end's rate:
the start bit and any zero data bits after it. On macOS the model's timer runs
in whole milliseconds and catches up in bursts; above about 160000 bit/s bytes
can take longer than the line would.
`serialhost.py` wraps the socket and the QMP side:

```python
from serialhost import Accessory
with Accessory('/tmp/ipodvm/vm', rate=19200) as acc:
    acc.plug()
    acc.wait_autobaud()
    acc.send(bytes.fromhex('ffff55020009f5'))  # 0xFF for autobaud, then iAP1
    print(acc.receive(timeout=2.0).hex())
```

`python3 serialhost.py RUN send HEX --rate N` and `serialhost.py RUN listen`
do the same from a shell. One program at a time holds the socket. A bare
`-serial stdio` or another `-serial` chardev also runs at 57600 8N1 until
`qom-set /machine serial-rate` changes it. Firmware 2.0.5 sets up the UART at
boot and re-arms autobaud on every plug and unplug. The model is in
`hw/arm/ipod_classic/ipod_classic_uart.c`.

`hold on|off` moves the Hold switch on a running VM (QMP
`qom-set /machine hold true|false`). VMs start unlocked. The PMU raises its
hold interrupt, so the firmware re-reads the switch at once. While locked the
firmware parks the click wheel lines, so wheel and button input is dropped;
a key still wakes the VM from standby.

`battery RAW` sets the raw battery reading, 0–1023, that the PMU's A/D
converter returns on a running VM (QMP `qom-set /machine battery`);
`launch --battery RAW` sets it at start-up (default 844). Apple's scaling of
the reading is not known, so it is given raw. On battery power the firmware
follows a change within a minute or two: at 400 the status-bar battery is red; at 0 it
shows "Low Battery — Connect to Power" and powers off, leaving that screen
in the frame. Standby or a wake at 0 powers off without the screen, so lower
the reading while the VM is awake. The Charging screen on the adapter does
not follow the reading.

`launch --sysinfo FILE` hands the OS a 0x120-byte SysInfo block of your own
instead of the machine's default (QEMU `-M iPod-Classic,sysinfo=FILE`). The
firmware reads its region flags from the word at 0x94: bit 0 marks an iPod
with the EU volume ceiling, bit 7 one with the EU Volume Limit screens and the
high-volume warning. A block needs the machine's hardware id at 0x84, DRAM
size and base at 0xe0 and 0xe4, IRAM size at 0xe8 (0x40000 for hibernation),
and the loader version at 0x11c (see
`S5L8702_SYSINFO_*` in `include/hw/arm/ipod_classic/ipod_classic.h`).

`launch --drive hdd|flash|ce-ata` picks the drive the VM reports and how fast it
answers. `hdd` reports a Toshiba MK1634GAL (4200 rpm) and models its seeks,
rotation, read-ahead, transfer rate and the spin-up after STANDBY IMMEDIATE;
`flash` reports an iFlash adapter (rotation rate 1) with a fixed cost per
command and its transfer rates. Both cap transfers at the ATA mode the
firmware sets (UDMA 4). `ce-ata` puts the disk on the CE-ATA bus of the thick
2007 iPod classic and reports a Samsung HS161JQ. The 4200 rpm come from parts
sellers. Its seeks, rotation, spin-up and media rate are those of the Toshiba,
which is an assumption. `SDCITRACE=1` logs its commands to `qemu.log`. Its
properties belong to `s5l8702.sdci`. Without `--drive` the disk reports no rotation rate and
answers at host speed. `ATATRACE=1` logs every ATA register access to
`qemu.log`, with the busy time of each command on `ATA TIME` lines. Each
number of the model is a property of `s5l8702.ata` (listed in
`hw/arm/ipod_classic/ipod_classic_ata.c`, the model is described in
`ipod_classic_disk_timing.c`), e.g.
`--qemu-arg=-global --qemu-arg=driver=s5l8702.ata,property=spinup-ms,value=3000`;
the short `-global s5l8702.ata.spinup-ms=3000` form splits at the dot in the
device name. Disk delays are guest time and follow `speed N`.

`launch --cpu ipod` runs guest code as fast as an iPod classic. The CPU
retires 209 million instructions a second at 216 MHz (QEMU
`-icount mips=209,align=on`) and follows the clock the firmware sets: 216 MHz
while it works, 18 MHz about ten seconds after the last input. A model of the
ARM926's caches and write buffer adds what cache misses, stores to SDRAM, taken
branches, loads and LDM/STM cost (`target/arm/tcg/cache_model.c`). Against an
iPod running a CPU benchmark (alu loop, memcpy, pointer chase, framebuffer
fill, text) each test lands within 5% of the device. `--cpu-mips N` sets
another rate. The firmware's timers and the disk run on the same clock. When
the host falls behind, the guest keeps at most 100 ms of it to catch up and
`status` shows the time written off. `speed N` speeds the CPU up with the timers.
The model's costs are machine properties (`cache-read-miss`,
`cache-write-drain` and the other `cache-*`; `qom-set /machine
cache-read-miss 40` while running). Audio decoding runs on the host
and the LCD takes no time, so neither costs the guest CPU time.

`launch --qemu-arg ARG` appends an argument to the QEMU command line; repeat
it for each word, and write `--qemu-arg=-global` for a value that starts with a
dash.

`speed N` fast-forwards guest time on a running VM (QMP
`qom-set /machine speed N`, 1–64, 1 = real time). It runs the timer block N
times faster, and the firmware takes its kernel tick (timer B) and its
microsecond counter (timer E) from that block, so timeouts such as the
two-minute standby pass N times sooner. `wait --until asleep` runs at speed
16 by default and restores the previous speed afterwards, also on a timeout
or error, reaching standby in about 10 s; `--speed` overrides the factor and
`run N --speed F` does the same for a fixed run. Device timers (wheel, LCD,
I²C, SM1, I²S, audio) and the PMU's RTC keep real time, so set `speed 1`
before checking input, navigation or audio. The value survives a guest reset; `status`
reports it.

`launch` opens an SDL window showing the live screen; it also accepts keys
typed into it, and plays the guest's audio through the host's output
(`AUDIOLIVE=1`, `AUDIOGAIN=20`). Headless VMs are silent. `--record-audio`
writes the guest's output to the run's `audio.wav` (16-bit stereo PCM) in
either mode. Paused guests show their last frame. The title (also shown by
`list` and `status`) names the VM, the repository and branch it was launched
from, and the Claude Code session ID prefix when there is one; override it
with `--title`. Cmd+S in the window saves the screen as
`~/Desktop/ipodvm-NAME-YYYYMMDD-HHMMSS.png` and flashes the file name in the
title; this is separate from `shot` and the run's `shots/`. `--headless` runs
without a window.

## Start-up screens

`launch` normally starts the OS directly. With `--flash` the VM goes through the
bootloader and shows the Rockbox messages and the Apple logo:

```sh
ipodvm flash --updater aupd.bin --bootloader bootloader-ipod6g.ipod --out reprise.nor
ipodvm launch --firmware build/reprise.bin --disk test.img --flash reprise.nor
```

- `--updater` takes the [decrypted `aupd`](../../docs/ipod/firmware.md#apple-firmware-for-the-ipod-classic)
  of firmware 2.0.x. `--bootloader` takes the bootloader of a RepriseOS build.
- `launch` copies `--firmware` and `loader.bin` to `/Reprise/Firmware` on the run's
  disk. It looks for `loader.bin` next to `--firmware`; `--loader` names another.
- When the firmware restarts, the start-up screens show again.
- `launch` returns when the OS shows its first screen. It stops with an error when
  the bootloader shows a message for 25 s. `--no-wait` with `shot`
  catches the screens before it.
- The image has no serial number and no FireWire ID of an iPod.
- `--sysinfo` does not go with `--flash`: the boot loader writes that block.
- With `--drive ce-ata` the bootloader needs a disk with
  [4096-byte sectors](../../docs/ipod/disks.md#ce-ata).

`--boot-key` holds a key while the iPod starts:

| Key | Starts |
| --- | --- |
| none | RepriseOS |
| `menu` | Apple's firmware |
| `play` | Rockbox, from `/.rockbox/rockbox.ipod` on the disk |

Apple's boot loader reads the OS from the firmware partition, where it has to be
decrypted. `ipodvm disk --firmware-partition osos.bin` puts it there.

Without `--bootloader` the flash holds only Apple's boot loader. `launch` then
puts `--firmware`, a decrypted `osos`, on the firmware partition of the run's
disk:

```sh
ipodvm flash --updater aupd.bin --out apple.nor
ipodvm launch --firmware osos.bin --disk test.img --flash apple.nor
```

## TV cable

`tv plug [--type composite|s-video|component]`, `tv unplug` and `tv status` are
a TV cable on the dock connector. Set TV Out to On in the iPod's Videos or
Photos settings, then start a video or a slideshow. A second window opens with
the TV picture. It closes when TV out stops or the cable is pulled. Closing the
window yourself hides it until TV out starts again. `shot --tv` saves the
picture, also with `--headless`. `tv status` shows the signal and the layers.
TV Signal sets NTSC or PAL. TV Screen sets 4:3 or 16:9 for videos.

`tv plug` works with firmware 2.0.5 and RepriseOS. The cable is an accessory on
the dock's serial line, like the [radio](#radio-and-microphones), and Apple's
signature check is skipped in the same way. It tells the iPod its signal type.
`launch --accessory tv-cable` starts with a composite cable in.

`TVTRACE=1` logs the TV registers. [TV out](../../docs/ipod/classic-hardware.md#tv-out)
describes the hardware and what the picture leaves out.

## Radio and microphones

These work with firmware 2.0.5 and RepriseOS.

`radio plug` puts Apple's Radio Remote into the dock. The main menu gets a Radio
row, and Settings a Radio Regions row. `radio unplug` takes it out.

| Command | Does |
| --- | --- |
| `radio plug [--stations FILE] [--tagging]` | radio in; returns once the iPod has accepted it |
| `radio status` | frequency, station and power |
| `radio stations FILE` | replaces the stations while the radio is in |
| `radio rds [--mhz N] [--station NAME] [--text TEXT]` | changes a station's name or text (default: the tuned station) |
| `radio press play\|up\|down\|next\|prev` | presses a button on the remote |
| `radio tag [--title NAME] [--artist NAME]` | tags the song that plays; needs `--tagging` |

The stations are made up. Between them the radio plays noise. A stations file is a
JSON list. Only `mhz` is required:

```json
[{"mhz": 98.5, "name": "BEAT FM", "text": "Pulse", "signal": 180,
  "stereo": true, "sound": "tone,hz=880,db=-12,beat=2"}]
```

`signal` goes from 0 to 255. `sound` is `silence`, `noise[,db=N]`,
`tone[,hz=N][,db=N][,beat=N][,noise=N]` or
`wav[,db=N][,noise=N],path=/absolute/file.wav`. An empty list is a radio without
reception.

`radio tag` is the Tag button of a radio. The iPod stores a `.plist` with the song
and a signature in `/iPod_Control/Device/Accessories/Tags`. The title is the radio
text unless `--title` names one.

`mic plug --dock` is a microphone in the dock. `mic plug --headset` is a headset
with a microphone and a remote in the headphone jack. Both bring up Voice Memos.

| Command | Does |
| --- | --- |
| `mic plug --dock\|--headset [SOUND]` | microphone in |
| `mic sound [--dock\|--headset] SOUND` | changes what it hears while it is in |
| `mic press center\|up\|down [--count N] [--hold S]` | presses the headset's remote; `--count 2` is a double click |
| `mic unplug [--dock\|--headset]`, `mic status` | takes it out; shows what is in |

With a microphone in the dock and a headset, `mic sound` and `mic unplug` need
`--dock` or `--headset`.

SOUND is `--tone HZ`, `--wav FILE`, `--silence` or `--live`, with `--level DB`,
`--beat HZ` and `--noise DB`. Without one the microphone hears a 1 kHz tone.
`--beat` swells the tone that many times per second.

`--live` uses the Mac's microphone. It needs a VM with a window, and macOS asks for
permission the first time. It stops with `mic unplug` or another sound, and no
other command turns it on.

`launch --accessory NAME` plugs one in before the iPod starts. NAME is `radio`,
`dock-mic`, `headset`, `dock`, `tv-cable`, `speakers` or `no-headphones`.
The dock connector holds one accessory at a time: the radio, a microphone, a
[dock or speakers](#docks-and-headphones), a TV cable or a serial accessory. A
headset goes with any of them. `--record-audio` also writes `headphones.wav`, which
holds the radio. `audio.wav` does not.

Launch with `--drive hdd` to play a memo after recording it. With the default disk
speed a fault in firmware 2.0.5 leaves playback at 0:00 after a recording. A new
launch clears it.

Apple's signature check is skipped. While the iPod authenticates a dock accessory,
the check answers "accepted". The original code is back right after. If RepriseOS
replaces that check itself, it is left alone; `status --json` then shows
`"signature": "firmware"`. The check itself is not tested. The accessory runs as a
small daemon per VM (`accessory.py`), and `accessory.log` in the run directory
lists its packets. The packets and the hardware are in
[FM radio and microphones](../../docs/ipod/radio-and-microphones.md).

## Docks and headphones

These work with firmware 2.0.5 and RepriseOS.

`dock plug` puts a dock with a display into the dock connector, like a car kit. It
browses the library and plays music. While it browses, the iPod shows the dock's
name and "Ok to disconnect." `dock plug --remote` is a dock with a remote. The iPod keeps its
menus. `dock plug --transmitter` is an FM transmitter. `dock status` shows whether
the iPod told it to transmit.

| Command | Does |
| --- | --- |
| `dock plug [--display\|--remote\|--transmitter]` | dock in; returns once the iPod has accepted it |
| `dock press BUTTON [--hold S]` | presses a button, for example `play-pause`, `next`, `volume-up` or `menu` |
| `dock now-playing` | song, position, volume, shuffle and repeat |
| `dock browse CATEGORY [--in CATEGORY:INDEX] [--start N] [--count N]` | lists part of the library |
| `dock play INDEX [--in CATEGORY:INDEX]` | plays the songs of a selection, from song INDEX |
| `dock cover [--out FILE]` | saves the cover of the playing song as a PNG |
| `dock attach`, `dock detach` | shows the attached screen; gives the menus back |
| `dock send LINGO COMMAND [HEX] [--wait S]` | sends any packet and prints what comes back |
| `dock unplug`, `dock status` | takes it out; shows what is in |

CATEGORY is `playlists`, `artists`, `albums`, `genres`, `songs`, `composers`,
`audiobooks` or `podcasts`. `--in` goes into an entry and can be repeated:

```sh
ipodvm.py dock browse albums
ipodvm.py dock browse songs --in albums:3
ipodvm.py dock play 0 --in albums:3
```

`browse` and `play` need a display dock. The packets are in
[Dock accessories](../../docs/ipod/dock-accessories.md).

`speakers plug` is a speaker dock with tone presets. The main menu gets a Speakers
row with Tone Control and Backlight. `speakers status` names the preset that was
chosen on the iPod. `--preset NAME` replaces the presets and can be repeated.
`speakers unplug` takes it out.

After `usb unplug` from a computer, wait until the main menu is back before a dock
or a car goes in. Firmware 2.0.5 crashes when one starts to browse while the iPod
still loads its library.

VMs start with plain headphones in the jack. `headphones unplug` leaves the jack
empty, and playback pauses after about a second. Playback does not pause while a dock
is in. `headphones plug` puts them back. `headphones status` shows what is in the
jack. After `mic unplug --headset` plain headphones are in the jack.

## USB car and digital audio

`car plug` connects the iPod to a car's USB port. The car takes the iPod's sound and
controls it. It tries iAP2 first and then iAP1. `--iap1` or `--iap2` picks one. iAP2
needs RepriseOS with the iAP2 Accessories extension.

The commands are those of [`dock`](#docks-and-headphones), with `car` in place of
`dock`. Over iAP2 only `press` and `now-playing` work.

The sound goes to `usb-audio.wav` in the run directory. Each new connection and each
new sample rate starts another file, such as `usb-audio-2.wav`. `car status` names the
file and shows the rate and the length.

`usb play` sends sound to an iPod with the USB Audio In extension. Set Settings >
Computer to USB Audio, then use `usb plug --no-mount` and `usb play`.

| Command | Does |
| --- | --- |
| `usb play [--tone HZ] [--rate 44100\|48000]` | plays a tone (default: 1 kHz at 48 kHz) |
| `usb play --wav FILE` | plays a WAV once |
| `usb silence` | stops the sound |

`usb status` counts the packets. `late` goes up for every 0.1 s in which none could be
sent, for example on a busy Mac or while the VM is paused. The sound can have a gap
there. With 48 kHz sound `audio.wav` still says 44.1 kHz and
plays too low.

A radio, a dock microphone, speakers or a TV cable can be in the dock connector at the
same time. The iPod refuses a `dock` while a car is in. The packets are in
[Dock accessories](../../docs/ipod/dock-accessories.md#usb).

## Reading the screen

`screen` returns the title, the visible rows (label, value such as `Off`,
second-line detail such as `99 Songs`), the selected row and the preview pane
text. `state` is `list`, `other` (Now Playing, About, …; `text` holds its
strings), `charging` (the idle Charging screen; any key wakes it), `blank` or
`panic` (the RepriseOS payload's OS PANIC screen).

Text is what the firmware draws, in any language and complete even where the
screen truncates or scrolls it. A read stops the guest at the top of its UI
loop, calls `View_InvalidateRect` on the root view and collects every string
of the redraw that follows with breakpoints on `TextView_DrawString`, the
marquee draw and `GraphicsContext_DrawUtf8` (extension canvas pages); no
breakpoint stays behind. It takes 0.1 to 0.3 s, during which live audio can
gap. A paused guest runs a frame or two and stays stopped.
The addresses are those of firmware 2.0.5; other firmware gives no text.
Neither does a UI loop that does not run (boot, standby, a busy UI task; the
read gives up after a second), and during a screen transition only the title
is drawn. `goto` reads after the screen has settled.

The selected row is the one whose text view has the selected-row class, or
the one under the selection bar when no view has it. Row geometry comes from
the selection bar, which is found from pixels rather
than a fixed colour, so it does not depend on the theme, accent colour or dark
mode: it is the longest run of rows, at most 70 px tall, whose colour at x = 1
or x = 158 (inside the bar on half- and full-width lists, which covers rows
where a scrolling label crosses x = 1) differs strongly from the list
background, trimmed to its first and last row marked at x = 1 (a scrollbar
thumb next to the bar also marks x = 158). The bar's width, followed pixel by
pixel along its top and bottom rows, separates half-width lists with a
preview pane from full-width lists. On lists with artwork the bar is looked
for at the column where the text starts.

## Navigating

`goto Settings/Theme` returns to the main menu with Menu (passing the
Language screen and waking the Charging screen), then for each label scrolls
until that row is selected and opens it. Labels match exactly, then as a
prefix, ignoring case. Rows not on screen are searched downwards, then
upwards; the error lists every row seen. `--here` starts from the current
screen. Selecting a toggle row toggles it.

Wheel keys go in batches of at most three, and each batch is verified by
reading the screen again. Opening a row uses the verified Select below.
Change detection during navigation compares only the list area, without
the preview pane (which animates) and the scrollbar strip at the list's right
edge (shown for about two seconds after scrolling).

## Input

| Command | Behaviour |
| --- | --- |
| `key KEYS…` | resume, send each key and wait for the screen to settle, screenshot; reports whether the frame changed and `woke` if the guest was in standby |
| `select`, `menu` | sample the screen for 1.5 s to find areas that animate on their own, press, and verify the frame changed outside them; if not, run the guest up to `--settle` s (default 25) more, then wheel-touch and retry only if the touch left the frame unchanged |
| `wait --until change\|stable\|asleep` | run the guest until the frame differs from the start, two polls match, or the firmware is in standby (at `--speed`, default 16 for `asleep`) |
| `run [N] [--speed F]`, `pause` | resume (for N seconds, then pause) or pause |
| `shot [FILE] [--tv]` | screenshot of the LCD or the TV (default: next file in `shots/`) |
| `status` | run state, standby, PC/LR, title, firmware, profiler, power, speed, hold, video frames decoded |
| `power adapter\|usb\|battery` | change the external power the PMU reports while running |
| `hold on\|off` | move the Hold switch while running (`on` = locked) |
| `serial plug\|unplug\|status` | plug in or pull a dock serial accessory; `plug` takes the far end's `--rate`, `--format`, `--id` |
| `radio …`, `mic …` | plug in and drive the FM radio, a dock microphone or a headset; see [Radio and microphones](#radio-and-microphones) |
| `dock …`, `headphones …` | plug in and drive a dock or an FM transmitter; empty the headphone jack; see [Docks and headphones](#docks-and-headphones) |
| `speakers …` | plug in a speaker dock; see [Docks and headphones](#docks-and-headphones) |
| `car …` | connect a car over USB; see [USB car and digital audio](#usb-car-and-digital-audio) |
| `tv plug\|unplug\|status` | connect or pull a TV cable; `plug` takes `--type composite\|s-video\|component` |
| `speed N` | run guest time N times faster (1–64) while running |
| `hmp LINE…` | raw HMP command, e.g. `hmp info registers` |
| `list`, `quit` | list VMs under `/tmp/ipodvm`; stop one |
| `prune [NAME…] [--days N] [--dry-run]` | delete stopped run directories |

Keys: `ret`/`select`, `w`/`menu`, `q`/`up`, `e`/`down`, `a`/`prev`,
`d`/`next`, `s`/`play`.

Each key is held 200 ms (`sendkey KEY 200`). The screen then counts as
settled once it has changed and stayed the same for two polls 0.25 s apart,
at least 0.4 s after the key. A key that changes nothing, or a screen that
keeps animating, waits the full limit: 3 s after a wheel key, 5 s after a
button. The screenshot can lag the guest, so an unchanged frame does not prove
a dropped key.

A successful QMP reply only means the key was delivered. Marquee labels,
scrolling captions and animated previews change the frame on their own, so
`select` and `menu` first record which bands of the screen change without
input and leave them out of the comparison (the result's `animated` lists them
as `[x, y, w, h]`). A change of at most 60 rows below the title bar is sampled
again before it counts, in case a marquee was paused during the first sample.
Text changing inside an animated band, such as a value next to a scrolling
label, is not seen. When more than half of the compared area animates, the
press is sent once, not retried, and the result carries a `warning`.
`--region X,Y,W,H` narrows the comparison to a stable area such as the title
bar (`--region 0,0,150,20`). The wheel touch (`q e`, or `e q` on the
top row in `goto`) can move the selection at a list edge; the press then
stops and reports instead of retrying.

`key`, `select`, `menu` and `wait` leave the guest running; `--pause` pauses
it afterwards. A paused guest gets no run time: work that needs time (artwork
loads, Settings) needs `run N` or `wait`.

In standby the firmware has gated its clocks and halted the CPU; the screen
keeps its last frame and `screen` and `status` report `asleep`. Any key wakes
it, and that key is also delivered to the user interface.

For a firmware 2.0.5 hibernation test, run `power battery`, `wait --until asleep`,
`hibernate`, then `wake-hibernate` on the same VM. The first sleep is ordinary
standby. The test sets the power controller’s sleep-after-wake flag and sends
Menu to trigger requested sleep. It pauses in the IRAM loop. The raw firmware
launcher skips the bootloader, so the wake command checks the hibernation
header and transfers control to the stock resume routine. This tests the
firmware save and restore paths without simulating a physical power cycle.

When the RepriseOS payload crashes, it draws its OS PANIC screen and halts.
Every poll checks for that screen (only the panic background colour and white,
with white in the "OS PANIC" title box). `key`, `select`, `menu`, `wait` and
`goto` then stop sending input and fail with the panic reason and LR or PC
read from the screen, plus a screenshot.

## Debugging

These commands talk to QEMU's GDB stub on the run's `gdb.sock` directly, so no
GDB is needed. Each one pauses the guest and leaves it paused.

| Command | Behaviour |
| --- | --- |
| `peek ADDR [LEN]` | read memory (default 64 bytes) as little-endian words |
| `poke ADDR HEX…`, `poke ADDR --word VAL…` | write memory, e.g. `poke 0x081215d8 --word 0xe12fff1e` (`bx lr`); prints the bytes it replaced, which undo the patch when written back |
| `break POINT… [--keys KEYS…] [--timeout S] [--hits N] [--dump WHERE:LEN] [--stack LEN]` | run until a point hits; report registers, `--stack` bytes from SP (default 64) and each `--dump` (`0xADDR:LEN` or `r0:LEN`) per hit, then screenshot |
| `step [N]` | single-step N instructions; prints each PC and the final registers |
| `reg NAME VALUE` | set `r0`–`r15`, `sp`, `lr`, `pc` or `cpsr` |

Points: `ADDR` is a breakpoint (an odd address is Thumb), `hw:ADDR` a hardware
breakpoint, and `w:ADDR[:LEN]`, `r:ADDR[:LEN]`, `a:ADDR[:LEN]` write, read
and access watchpoints (default 4 bytes). `--keys` are sent 1 s of guest time
apart once the guest runs, and sending stops at the first hit. A watchpoint
stops before the access: PC is the accessing instruction, memory still holds
the old value (`step` performs the access), and `watch` gives the accessed
address.

Points last only for one `break`: QEMU drops every breakpoint when a client
detaches or sends GDB's initial `?` query, so the tool sends neither. It
removes its points before returning and leaves the guest paused, also after a
timeout (`hit: false` with PC and LR). After a hit, `status` reports the run
state `debug`; `run`, `key` and the other commands resume from it as from a
pause.

Memory writes invalidate translated code, so a `poke` into code takes effect
on the next call. The firmware copies its code into place during boot, so
patch code after boot, or `break` on an early boot address and `poke` at the
hit.

## MCP server

```sh
claude mcp add ipodvm -- python3 /path/to/emulator/tools/ipodvm/mcp_server.py
```

Tools: `disk_prepare`, `vm_launch` (`repo` names the firmware repository;
relative paths resolve against it),
`vm_list`, `vm_status`, `vm_power`, `vm_usb`, `vm_serial`, `vm_tv`, `vm_radio`, `vm_mic`, `vm_dock`, `vm_speakers`, `vm_car`, `vm_headphones`, `vm_hold`, `vm_speed`, `vm_quit`, `vm_run`, `vm_pause`, `vm_prune`, `screen`, `goto`,
`press`, `select`, `menu`, `screenshot`, `wait`, `profile_keys`,
`profile_dump`, `profile_control`, `hmp`, and the debugging tools `mem_read`,
`mem_write`, `debug_break`, `debug_step` and `reg_write`. Results are JSON text; pass
`image: true` (or use `screenshot`) to also receive the PNG. Launch takes
tens of seconds; navigation takes a few seconds per step.

## Function profiler

```sh
ipodvm launch --firmware … --disk … --elf .build/payload/payload.elf \
    --profile 'rvx_*' --fn 0x081215d8:UIProcessMessage [--trace] [--signpost]
ipodvm profile keys e e            # reset, send keys, dump, report
ipodvm profile reset|start|stop|dump
```

`--profile GLOB…` selects payload functions from `--elf` (all when no glob is
given; interworking veneers are skipped). `--elf` must be the `payload.elf`
built with `--firmware`: launch compares each selected function's entry
bytes with the image and refuses on a mismatch. Copy the ELF next to the
image when you build it, since later builds overwrite `.build/payload`.
`--fn ADDR:NAME` adds stock-firmware functions (runtime addresses, as in
`payload/native/bindings.h`) and works with any firmware.

The [`funcprof`](../../contrib/plugins/funcprof.c) TCG plugin does the
measurement without halting the CPU. Per function it reports calls,
inclusive and self guest instructions, the largest call, host emulation time,
and unclosed entries. `incl` covers all callees. `self` subtracts watched
callees only, so stock code that a hook calls counts as the hook's own cost
until that stock function is also watched with `--fn`. Hooks entered by a
patched branch (stale LR, resume through `ldr pc`) never return to their
caller and appear only as unclosed.

`--fn-file PATH` adds functions from a file, one `0xADDR NAME` per line.

### Tasks

```sh
ipodvm launch … --fn … --task-entry 0x22003080:irq   # 2.0.5 IRQ_Entry
ipodvm profile tasks               # once the guest has booted
```

Without task information, the instructions of an interrupt handler or of
another RTXC task that preempts a watched call are charged to that call.
`profile tasks` reads the stock 2.0.5 kernel's task table, writes
`profile.tasks` in the run directory (stack ranges and thread names, the
kernel stack as `kernel`) and hands it to the plugin. From then on the plugin
keeps one call stack per task and charges each instruction to the task whose
stack SP is in; the dump and the report gain a per-task table (`insns`,
`switches`). A task switch is noticed at the instruction after one that
loads SP, returns from an exception, writes CPSR or enters a supervisor
call. An exception entry named with `--task-entry` (or an `entry` line in a
task file passed with `--tasks`) names the stack it runs on; `profile tasks`
writes the IRQ entry too, but entries only take effect for code translated
after they are known, so pass `--task-entry` at launch. A stack no range
lists appears as `stack@0x…`.

`--trace` writes `<summary>.trace.json` in Chrome trace format for
<https://ui.perfetto.dev>; `--timeline insns` puts instructions on the time
axis (1 µs = 1 instruction) instead of host time.

### Heap profiling

```sh
ipodvm launch --firmware … --disk … --heap \
    [--symbols <firmware repo>/ghidra/analysis/2.0.5/osos/functions.jsonl] \
    [--elf … --profile 'rvx_*']
ipodvm profile keys ret            # what this input allocated, and what it left live
ipodvm profile heap                # heap section only
```

`--heap` with no hooks tracks the stock 2.0.5 allocator through
[`heap-hooks-2.0.5.txt`](heap-hooks-2.0.5.txt). That file lists the shims in
front of the core allocator and the core free, with their argument registers.
`--heap 0xADDR:KIND[:NAME]…` replaces the list with other hooks. The formats
are described in the plugin header. The plugin tracks every block from the
first guest instruction, so the live totals cover the whole native heap, not
just the recording window.

| Field | Meaning |
|---|---|
| `live_bytes`, `live_count` | Blocks allocated now, overall and per heap instance (the allocator's first argument) |
| `peak_bytes` | Highest live total while recording since the last reset |
| `allocs`, `bytes`, `frees`, `freed_bytes` | Activity while recording since the last reset |
| `failed`, `dropped`, `pending` | Allocations that returned null; allocations whose return was lost because more than 32 were waiting; allocations waiting at dump time |
| Sites | Return addresses of allocation calls. They are named from `--elf` (payload) and `--symbols` (a Ghidra `functions.jsonl` export, for stock code). |
| `holding` | Sites ranked by the live bytes they allocated at any time |
| `leaking` | Sites ranked by blocks allocated while recording since the last reset that are still live, with the largest examples (pointer, size, allocation sequence number) |
| `alloc_calls`, `alloc_bytes`, `free_calls`, `freed_bytes` (per function) | Allocations and tracked frees while that watched function was the innermost open frame |
| `alloc_incl`, `freed_incl` (per function) | The same bytes while it or a watched callee was |

Sizes are the requested sizes. Allocator headers and rounding are not
counted. `untracked_frees` (a free of a pointer that was never seen allocated)
and `replaced` (an allocation that returned a pointer still live) are both 0
when the hooks cover every allocator path. A nonzero value means an allocator
entry point is missing from the hook list. To cross-check a 2.0.5 heap, read
its live-block counter at heap + 0x390: `ipodvm hmp 'xp /1wd 0x…'` should match
that heap's `live_count`.

### Instruments

`--signpost` emits an `os_signpost` interval per call (subsystem
`org.qemu.ipod.funcprof`, category Points of Interest; the message carries the
function name and instruction count).

```sh
ipodvm instruments --time 20 e e   # Time Profiler on the QEMU process, then keys
```

records with `xctrace` and opens the trace: the Points of Interest lane shows
guest calls next to the host CPU profile of QEMU's own code (TCG, device
models, audio HLE). Any other template works via `--template`.

### What the numbers mean

TCG is not cycle-accurate. Instruction counts are instructions retired by
the emulated CPU, not ARM926 cycles: they ignore caches, memory wait states
and per-instruction cost (`launch --cpu ipod` models those for guest time,
not for the profiler's counts). Guest timers follow host time, so timer-driven work
and interrupts (which count towards whichever call is open) vary slightly
between runs. Host times measure emulation speed. Use instruction counts to
compare two versions of the same code under the same input; measure absolute
time on the device.
