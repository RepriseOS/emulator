# FM radio and microphones

The iPod classic shows Radio with Apple's Radio Remote in the dock, and Voice
Memos with a microphone in the dock or a headset in the jack. The machine models
the audio inputs and the headset. `tools/ipodvm/accessory.py` plays the two dock
accessories. [ipodvm](../../tools/ipodvm/README.md#radio-and-microphones) has the
commands.

Addresses and behaviour are those of firmware 2.0.5. They come from its
disassembly and from VMs. Tuner packets and part of the headset registers come
from Rockbox. Levels, noise and accessory timing are assumed.

## Sound path

| Input | Codec pin | Used by | Property |
|---|---|---|---|
| dock line-in | AIN1 | Radio Remote, dock microphone | `line-in` |
| headphone jack microphone | AIN2 | headset | `headset-mic` |

The routine `0x08088b00` sets up the codec. Its argument is a set of bits:

| Value | Use |
|---|---|
| `0x201` | record from the dock |
| `0x601` | record from the headset |
| `0x10f` | play the radio |

- A recording comes in through the I2S receiver. DMA controller 0 takes it to
  memory with request line `0xb`.
- The codec mixes the radio straight into the headphone output. It does not cross
  the I2S, so `AUDIOWAV` records silence. `AUDIOJACKWAV` records it.
- Recordings are 16-bit mono WAV files in `/Recordings`, at 22,050 Hz with Low
  quality and 44,100 Hz with High.

## Dock accessories

Both speak iAP over the dock's serial line at 57600 8N1, with an identify
resistor of 500 kOhm.

The iPod asks each accessory to sign a challenge. The two calls of the signature
check are at `0x081893a8` and `0x081893fc`. A result of 0 accepts the accessory.

The iPod keeps a list of open requests and drops an answer without one. An
acknowledgement with status 0 closes a request. Status 6 with a time in
milliseconds keeps it open.

### Radio Remote: lingo 7

| iPod sends | Meaning | Answer |
|---|---|---|
| `01` | capabilities | `02` |
| `05` | power on or off | `00` |
| `08` | band: 1 is 87.5 to 108 MHz, 2 is 76 to 90, 3 is 76 to 108 | `00` |
| `09` | read the frequency | `0a`: kHz, signal |
| `0b` | set the frequency | `00` |
| `0e` | tuning step, stereo | `00` |
| `11` | seek threshold | `00` |
| `12` | seek | `00` with status 6, then `13`: kHz, signal |
| `14` | stereo | `15` |
| `1a`, `1c` | RDS ready, read RDS | `1b`, `1d` |
| `20` | RDS notifications | `00`, then `21` for each record |

- The iPod unmutes when `05` is acknowledged. An answer within a few milliseconds
  leaves the first station silent. After 0.2 s the iPod gives up.
- A seek without a result answers with the frequency `ffffffff`.
- RDS record `1e` is the station name and `04` the radio text. The Radio screen
  shows the text once the tuning scale is gone. A favourite shows the name as its
  title.
- The remote's buttons are lingo 2.

### Dock microphone: lingo 1

`06` tells the microphone what the iPod does: 0 records, 1 stops or pauses, 2
plays a memo, 3 stops playing. `07` asks for capabilities. `09` and `0b` read and
set a control.

## Headset

"Mikey" on I2C 0 serves the microphone contact of the jack and the remote's
buttons. Its registers are in `ipod_classic_mikey.h`.

- GPIO `0x56` (pin 86) is the jack's detect line, high while something is in the
  jack. The firmware announces a change after the line has been stable for a
  second.
- GPIO `0x76` is Mikey's interrupt, active low.
- The centre button plays and pauses. Two clicks act as Next and three as
  Previous.

Plain headphones are in the emulated jack unless `headphones` is off. Plugging a
headset in or out pulls the detect line low for 2.5 s. Playback pauses when the jack
empties. It does not pause while a dock accessory is in.

## Voice Memos

- The row shows while a microphone is in or a recording exists.
- Menu pauses a recording and offers Resume, Stop and Save, and Delete.
- Pulling the microphone out ends the recording and saves it.

After a recording, playback of memos and songs can stay at 0:00 until the iPod
restarts. The recorder's stop routine `0x081a6500` wakes the task that writes the
file, and marks the buffer for release at the end. A write that finishes first
leaves the 28 MB buffer taken. A VM shows this with the default disk speed and with
`--drive flash`. With `--drive hdd` playback works. Whether an iPod with flash
storage does this is unknown.
