# Testing with ipodvm

[`ipodvm`](../../tools/ipodvm/README.md) starts a RepriseOS VM with the settings
that screens and playback need. It sends input, reads the screen as text and
records audio. The settings are listed in
[Playback on the iPod classic](options.md#playback-on-the-ipod-classic).

## Prepare

- Copy the `reprise.bin` under test to `/Reprise/Firmware/reprise.bin` on the
  test disk. Extensions load only when the disk holds the firmware that is
  booted.
- Run `launch` from the RepriseOS source tree of that build, or pass
  `--layout`. `ipodvm` reads the payload address from its
  `payload/native/layout.h`.
- Give each VM its own name. `ipodvm` clones the disk for each run.

```sh
ipodvm disk --base library.img --out test.img --keep-themes \
    --copy build/reprise.bin:/Reprise/Firmware/reprise.bin
ipodvm launch -n test --firmware build/reprise.bin --disk test.img
ipodvm goto -n test Settings
ipodvm screen -n test
ipodvm quit -n test
```

## Drive the interface

`launch` returns when the first screen is stable. A black screen in the first
minute is part of a normal start.

Check the screen after each step. A successful `key` command means that QEMU
delivered the key. The firmware can drop a Select or Menu press. `select`,
`menu` and `goto` check that the screen changed and try again.

| Key | Action |
|---|---|
| `ret` | Select |
| `w` | Menu |
| `q` / `e` | wheel anticlockwise / clockwise |
| `a` / `d` | previous / next |
| `s` | Play/Pause |

## When a VM seems stuck

- A paused VM does not run. Use `ipodvm run`.
- On the power adapter the idle iPod shows the Charging screen. Any key leaves
  it.
- On USB or battery power the firmware enters standby after about two minutes.
  `ipodvm status` shows `asleep`, and any key wakes it. Playback keeps it awake.
- The Theme menu is hidden when the theme packs on the disk come from another
  build.

## Audio

`launch --record-audio` writes `audio.wav` in the run directory. Check that it
contains sound: a running player or a decoded track does not prove audible
output.

## What a VM cannot show

A file is decoded on the host with `ffmpeg`, so playback in a VM does not test
the iPod's audio and video decoders. A video that skips frames on an iPod can
play smoothly in a VM. Check audio quality, timing, memory limits and power use
on an iPod.
