"""Accessories for the emulated iPod's dock connector: Apple's Radio Remote,
a dock microphone, docks with a remote or a display, speakers, an FM transmitter
and a TV cable.

All speak iAP over the dock serial line (serialhost.py). The radio and the
microphone play into the line-in (the machine's line-in property). An accessory
outlives any one CLI call, so a small daemon plays it
(`python3 accessory.py serve <run> <kind>`).
It listens on the run's accessory.sock for one JSON request per line and
answers with one JSON line. core.py starts it on `radio plug`,
`mic plug --dock`, `dock plug`, `speakers plug` and `tv plug`. Every packet goes to
the run's accessory.log.

AUTHENTICATION. The iPod only opens most lingoes to an accessory that signs a
challenge with a key from Apple's authentication chip. This accessory has no
such key and sends an empty signature. While the iPod authenticates it,
core.iap_accept replaces the firmware's two calls of its signature check with
"accepted"; the calls are back right after. The rest of the handshake runs as
with a real accessory. The signature check itself is not tested.

SOURCES
  Tuner packets, capability bits and seek modes: Rockbox's
    apps/iap/iap-lingo7.c and firmware/drivers/tuner/ipod_remote_tuner.c by
    Laurent Gautier, GPL-2.0-or-later. Protocol facts, no code. Lengths and
    the packets the iPod accepts: static disassembly of firmware 2.0.5
    (0x08189cf8, 0x0818a654).
  Microphone packets: static disassembly of firmware 2.0.5 (0x081cd2bc,
    0x081cd4b4).
  Remote, display, Extended Interface and transmitter packets: Rockbox's
    apps/iap/iap-lingo0.c, iap-lingo2.c, iap-lingo3.c and iap-lingo4.c,
    GPL-2.0-or-later. Protocol facts, no code. Checked in VMs with firmware
    2.0.5.
  Speaker and song tag packets: static disassembly of firmware 2.0.5 by
    RepriseOS/reversing (docs/2.0.5/accessories.md). Checked in VMs.
  TV cable: static disassembly of firmware 2.0.5 (0x08185e18 marks an
    authenticated accessory, 0x08187254 takes the preferences).
  Skipping the signature check at its call sites: the idea of RepriseOS's
    iap-auth-bypass extension by RaduTek, GPL-3.0-only. No code.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import json
import os
from pathlib import Path
import plistlib
import queue
import signal
import socket
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import core  # noqa: E402
from serialhost import Accessory, SerialError  # noqa: E402

RATE = 57600
IDENTIFY_RETRY = 2.0        # s without an answer before identifying again
LINE_POLL = 0.5             # s between looks at the UART and the supply
STOP_POLL = 0.2             # s for a waiting request to see that it is over
LOG_BYTES = 64              # of a packet in the log
AUTHENTICATION_TIME = 10.0  # s until an unfinished authentication is given up
ANSWER_TIME = 5.0           # s for the iPod to answer a question
CLIENT_TIMEOUT = 5.0        # s for a client to send its request
MOST_SECONDS = 30           # that a request may take on purpose

GENERAL, MICROPHONE, SIMPLE_REMOTE, DISPLAY_REMOTE, EXTENDED = 0, 1, 2, 3, 4
TRANSMITTER, TUNER, SPEAKERS, STORAGE = 5, 7, 8, 12
# The command each lingo acknowledges with: status, then the command it is about.
ACK_COMMAND = {GENERAL: 0x02, SIMPLE_REMOTE: 0x01, DISPLAY_REMOTE: 0x00, EXTENDED: 0x01,
               STORAGE: 0x00}
ACK_NAMES = {1: 'unknown database category', 2: 'command failed', 3: 'out of resources',
             4: 'bad parameter', 5: 'unknown ID', 7: 'not authenticated'}
ACK_OK, ACK_BAD_PARAMETER = 0, 4
ACK_PENDING = 6

# IdentifyDeviceLingoes options: authenticate right after identifying, and
# draw more than the low-power limit only while in use.
OPTIONS = 0x2 | 0x4


class AccessoryError(Exception):
    pass


# ---- iAP1 packets ----------------------------------------------------------

def packet(lingo, command, data=b''):
    """FF 55 LENGTH LINGO COMMAND DATA CHECKSUM; the bytes after 55 sum to 0."""
    payload = bytes([lingo, command]) + bytes(data)
    if len(payload) < 0x100:
        body = bytes([len(payload)]) + payload
    else:
        body = b'\0' + len(payload).to_bytes(2, 'big') + payload
    return b'\xff\x55' + body + bytes([-sum(body) & 0xff])


class Parser:
    """Turns received bytes into (lingo, command, data) tuples."""

    def __init__(self):
        self.buffer = bytearray()

    def feed(self, data):
        self.buffer += data
        found = []
        while True:
            start = self.buffer.find(b'\xff\x55')
            if start < 0:
                del self.buffer[:max(0, len(self.buffer) - 1)]
                return found
            del self.buffer[:start]
            if len(self.buffer) < 5:
                return found
            length, head = self.buffer[2], 3
            if length == 0:
                length, head = int.from_bytes(self.buffer[3:5], 'big'), 5
            end = head + length + 1
            if len(self.buffer) < end:
                return found
            if length < 2 or sum(self.buffer[2:end]) & 0xff:
                del self.buffer[:2]     # not a packet; look for the next start
                continue
            payload = bytes(self.buffer[head:end - 1])
            found.append((payload[0], payload[1], payload[2:]))
            del self.buffer[:end]


# ---- the accessories -------------------------------------------------------

class Device:
    """What a dock accessory adds to the General lingo. Runs on the serial thread."""

    kind = ''
    lingoes = ()
    model = ''
    # The authentication chip's ID. The iPod has a table of them, at 0x089d5290
    # in firmware 2.0.5, each with a mask of lingoes. It wants a certificate for
    # 0x200 and refuses 0. 0x100 has lingoes 0-5, 7 and 8.
    key = 0x100

    def __init__(self, session):
        self.session = session

    def reset(self):
        """Power-on state."""

    def connect(self):
        """It goes into the connector. Runs on the main thread, as disconnect."""

    def disconnect(self):
        """It comes out."""

    def identifying(self):
        """The iPod forgets what it knew about the accessory."""

    def sounds(self):
        """Every sound it may play, to check before it goes in."""
        return []

    def accepted(self):
        """The iPod has authenticated it."""

    def handle(self, lingo, command, data):
        """Answer one packet of the device's own lingoes."""

    def status(self):
        return {}

    def request(self, request):
        raise AccessoryError(f'the {self.kind} does not take {request.get("cmd")!r}')


class Microphone(Device):
    kind = 'microphone'
    lingoes = (GENERAL, MICROPHONE)
    model = 'ipodvm Dock Microphone'

    # The mode changes of command 06.
    MODES = {0: 'recording', 1: 'idle', 2: 'playing', 3: 'idle'}

    def __init__(self, session, sound='tone', **_):
        super().__init__(session)
        self.sound = sound
        self.mode = 'idle'
        self.controls = {}

    def reset(self):
        self.mode, self.controls = 'idle', {}
        self.session.play(self.sound)

    def sounds(self):
        return [self.sound]

    def handle(self, lingo, command, data):
        if lingo != MICROPHONE:
            return
        send = self.session.send
        if command == 0x06 and data:            # mode change
            self.mode = self.MODES.get(data[0], f'mode {data[0]}')
            send(MICROPHONE, 0x04, [ACK_OK, command])
        elif command == 0x07:                   # capabilities: none of the extras
            send(MICROPHONE, 0x08, bytes(4))
        elif command == 0x09 and data:
            send(MICROPHONE, 0x0a, [data[0], self.controls.get(data[0], 0)])
        elif command == 0x0b and len(data) >= 2:
            self.controls[data[0]] = data[1]
            send(MICROPHONE, 0x04, [ACK_OK, command])

    def status(self):
        return {'mode': self.mode, 'sound': self.sound}

    def request(self, request):
        if request['cmd'] != 'sound':
            return super().request(request)
        self.session.check_sound(request['sound'])
        self.sound = request['sound']
        self.session.play(self.sound)
        return {}


DEFAULT_STATIONS = [
    {'mhz': 88.1, 'name': 'CLASSIC', 'text': 'Test Tone - 440 Hz', 'signal': 200,
     'sound': 'tone,hz=440,db=-12'},
    {'mhz': 93.3, 'name': 'STATIC', 'text': 'A weak station', 'signal': 40, 'stereo': False,
     'sound': 'tone,hz=660,db=-18,noise=-30'},
    {'mhz': 98.5, 'name': 'BEAT FM', 'text': 'Pulse - 880 Hz, twice a second', 'signal': 180,
     'sound': 'tone,hz=880,db=-12,beat=2'},
    {'mhz': 101.9, 'name': 'QUIET', 'text': '', 'signal': 150, 'sound': 'silence'},
    {'mhz': 107.7, 'name': 'TOP END', 'text': 'Test Tone - 1000 Hz', 'signal': 220,
     'sound': 'tone,hz=1000,db=-12'},
    {'mhz': 80.0, 'name': 'JAPAN FM', 'text': 'Test Tone - 550 Hz', 'signal': 200,
     'sound': 'tone,hz=550,db=-12'},
]
STATION_KEYS = {'mhz', 'name', 'text', 'signal', 'stereo', 'sound'}
NO_STATION = 'noise,db=-34'


def load_stations(stations):
    """Check a list of stations; returns {kHz: station}."""
    if not isinstance(stations, list):
        raise AccessoryError('stations must be a JSON list')
    table = {}
    for item in stations:
        if not isinstance(item, dict) or 'mhz' not in item:
            raise AccessoryError(f'a station needs "mhz": {item!r}')
        unknown = set(item) - STATION_KEYS
        if unknown:
            raise AccessoryError(f'unknown station key {sorted(unknown)}; '
                                 f'use {sorted(STATION_KEYS)}')
        khz = round(float(item['mhz']) * 1000)
        if not 76000 <= khz <= 108000:
            raise AccessoryError(f'{item["mhz"]} MHz is outside 76 to 108 MHz')
        signal = int(item.get('signal', 200))
        if not 0 <= signal <= 255:
            raise AccessoryError(f'signal must be 0 to 255, not {signal}')
        if str(item.get('sound', '')).startswith('live'):
            raise AccessoryError("a station cannot play the Mac's microphone")
        table[khz] = {'name': str(item.get('name', '')), 'text': str(item.get('text', '')),
                      'signal': signal, 'stereo': bool(item.get('stereo', True)),
                      'sound': str(item.get('sound', 'tone,db=-12'))}
    return table


class Tuner(Device):
    kind = 'radio'
    lingoes = (GENERAL, SIMPLE_REMOTE, TUNER)
    model = 'ipodvm Radio Remote'

    # What Apple's Radio Remote answers, from Rockbox: FM in all three bands,
    # power control, status notifications, seek with a threshold, mono, stereo
    # blend, deemphasis, RDS, signal level and stereo indicator.
    CAPABILITIES = bytes.fromhex('075e070e104b')
    BANDS = {1: (87500, 108000), 2: (76000, 90000), 3: (76000, 108000)}
    # Command 0E bits 0-1.
    STEPS = {0: 200, 1: 100, 2: 50}
    SEEK_TIME = 0.4
    POWER_UP_TIME = 0.1     # the iPod gives up after 0.2 s
    RDS_NAME, RDS_TEXT = 0x1e, 0x04
    RDS_PERIOD = 2.0
    BUTTONS = {'play': 0x01, 'up': 0x02, 'down': 0x04, 'next': 0x08, 'prev': 0x10}

    WRITE_SIZE = 500        # what the iPod takes of a file at once
    TAG_FILE = 1

    def __init__(self, session, stations=None, tagging=False, **_):
        super().__init__(session)
        if tagging:
            self.lingoes = (*self.lingoes, STORAGE)
            self.key = 0xdddd       # the only ID without a certificate that has lingo 12
        self.tags = 0
        self.stations = load_stations(DEFAULT_STATIONS if stations is None else stations)
        self.clear()

    def clear(self):
        self.power, self.band, self.khz = False, 1, 87500
        self.mode, self.threshold = 0, 0
        self.notify, self.rds = 0, 0
        self.status_bits = 0

    def reset(self):
        self.clear()
        self.tuned()

    def sounds(self):
        return [station['sound'] for station in self.stations.values()]

    @property
    def station(self):
        return self.stations.get(self.khz) if self.power else None

    def signal(self):
        return self.station['signal'] if self.station else 0

    def tuned(self):
        """The frequency, the power or the station list changed."""
        station = self.station
        self.session.play(station['sound'] if station else
                          NO_STATION if self.power else 'silence')
        self.session.cancel('rds')
        if station:
            self.session.later(0.3, self.send_rds, 'rds')

    def frequency(self):
        return self.khz.to_bytes(4, 'big') + bytes([self.signal()])

    def record(self, kind):
        """One RDS record: type, character set, text."""
        station = self.station
        if not station:
            return None
        if kind == self.RDS_NAME:
            text = station['name'].encode('latin-1', 'replace')[:8].ljust(8)
        elif kind == self.RDS_TEXT:
            text = station['text'].encode('latin-1', 'replace')[:64]
        else:
            return None
        return bytes([kind, 0]) + text

    def send_rds(self):
        for kind in (self.RDS_NAME, self.RDS_TEXT):
            record = self.record(kind)
            if record and self.rds & 1 << kind:
                self.session.send(TUNER, 0x21, record)
        self.session.later(self.RDS_PERIOD, self.send_rds, 'rds')

    def seek(self, operation):
        """1, 2, 5, 6 start at the band's end, the others at the frequency;
        odd ones go up. From 5 on, the signal threshold applies."""
        low, high = self.BANDS[self.band]
        up = operation & 1
        floor = max(1, self.threshold if operation >= 5 else 1)
        start = self.khz
        if operation in (1, 2, 5, 6):
            start = low - 1 if up else high + 1
        found = sorted((khz for khz, s in self.stations.items()
                        if low <= khz <= high and s['signal'] >= floor and khz != start),
                       reverse=not up)
        ahead = [khz for khz in found if (khz > start) == bool(up)]
        if ahead or found:
            self.khz = (ahead or found)[0]
            self.tuned()
            self.session.send(TUNER, 0x13, self.frequency())
        else:
            self.tuned()
            self.session.send(TUNER, 0x13, b'\xff\xff\xff\xff\0')

    def handle(self, lingo, command, data):
        if lingo != TUNER:
            return
        send = self.session.send
        reply = {
            0x01: lambda: (0x02, self.CAPABILITIES),
            0x03: lambda: (0x04, [self.power]),
            0x06: lambda: (0x07, [self.band]),
            0x09: lambda: (0x0a, self.frequency()),
            0x0c: lambda: (0x0d, [self.mode]),
            0x0f: lambda: (0x10, [self.threshold]),
            0x14: lambda: (0x15, [self.stereo_bits()]),
            0x16: lambda: (0x17, [self.notify]),
            0x1a: lambda: (0x1b, self.ready().to_bytes(4, 'big')),
            0x1e: lambda: (0x1f, self.rds.to_bytes(4, 'big')),
        }.get(command)
        if reply:
            send(TUNER, *reply())
            return
        if command == 0x1c and data:            # one RDS record
            record = self.record(data[0])
            if record:
                send(TUNER, 0x1d, record)
            else:
                send(TUNER, 0x00, [ACK_BAD_PARAMETER, command])
            return
        if command == 0x12 and data:            # seek
            self.session.cancel('seek')
            if not data[0]:
                send(TUNER, 0x00, [ACK_OK, command])
            else:
                # OK would close the request, and the iPod drops a result
                # without an open request. Pending keeps it open.
                send(TUNER, 0x00, bytes([ACK_PENDING, command])
                     + int(self.SEEK_TIME * 1000 + 2000).to_bytes(4, 'big'))
                self.session.play(NO_STATION)
                self.session.later(self.SEEK_TIME, lambda: self.seek(data[0]), 'seek')
            return
        status = ACK_OK
        if command == 0x05 and data:
            self.power = bool(data[0] & 1)
            self.session.cancel('seek')
            self.tuned()
            if self.power:
                # The iPod unmutes on this answer, but only after it has sent
                # the packets that follow. An answer at once is too early.
                self.session.later(self.POWER_UP_TIME, lambda: send(
                    TUNER, 0x00, [ACK_OK, command]), 'power')
                return
        elif command == 0x08 and data:
            if data[0] in self.BANDS:
                self.band = data[0]
                low, high = self.BANDS[self.band]
                self.khz = min(max(self.khz, low), high)
                self.tuned()
            else:
                status = ACK_BAD_PARAMETER
        elif command == 0x0b and len(data) == 4:
            khz = int.from_bytes(data, 'big')
            low, high = self.BANDS[self.band]
            if low <= khz <= high:
                self.session.cancel('seek')
                self.khz = khz
                self.tuned()
            else:
                status = ACK_BAD_PARAMETER
        elif command == 0x0e and data:
            self.mode = data[0]
        elif command == 0x11 and data:
            self.threshold = data[0]
        elif command == 0x18 and data:
            self.notify = data[0]
        elif command == 0x20 and len(data) == 4:
            self.rds = int.from_bytes(data, 'big')
            self.tuned()
        elif command != 0x24:
            status = ACK_BAD_PARAMETER
        send(TUNER, 0x00, [status, command])

    def stereo_bits(self):
        station = self.station
        return 0x04 if station and station['stereo'] else 0

    def ready(self):
        return 1 << self.RDS_NAME | 1 << self.RDS_TEXT if self.station else 0

    def tag(self, request):
        """The radio's Tag button: a file about the song goes to the iPod."""
        if STORAGE not in self.lingoes:
            raise AccessoryError('this radio cannot tag; use radio plug --tagging')
        if not self.session.authenticated:
            raise AccessoryError(f'the iPod has not accepted the radio: {self.session.state}')
        if not self.station:
            raise AccessoryError('the radio is off or receives no station')
        title = request.get('title') or self.station['text'] or 'Unknown'
        # The iPod stores the file as it comes. The keys are assumed.
        file = plistlib.dumps({
            'MajorVersion': 1, 'MinorVersion': 1, 'ManufacturerName': 'ipodvm',
            'DeviceName': self.model, 'MarkedTracks': [{
                'Name': title, 'Artist': request.get('artist') or 'Unknown',
                'StationFrequency': f'{self.khz / 1000:g}',
                'StationCallLetters': self.station['name'],
                'TimeStamp': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}]})
        ask = self.session.ask
        handle = ask(STORAGE, 0x12, [self.TAG_FILE], 0x04)[:1]
        for at in range(0, len(file), self.WRITE_SIZE):
            ask(STORAGE, 0x07, at.to_bytes(4, 'big') + handle + file[at:at + self.WRITE_SIZE])
        ask(STORAGE, 0x08, handle)
        self.tags += 1
        return {'tagged': title, 'bytes': len(file)}

    def status(self):
        station = self.station
        return {'power': self.power, 'mhz': self.khz / 1000, 'band': self.BANDS[self.band],
                'signal': self.signal(), 'station': station and dict(station),
                'tags': self.tags if STORAGE in self.lingoes else None,
                'stations': [khz / 1000 for khz in sorted(self.stations)]}

    def request(self, request):
        if request['cmd'] == 'stations':
            stations = load_stations(request['stations'])
            for station in stations.values():
                self.session.check_sound(station['sound'])
            self.stations = stations
            self.tuned()
            return {}
        if request['cmd'] == 'rds':
            khz = round(float(request['mhz']) * 1000) if request.get('mhz') else self.khz
            if khz not in self.stations:
                raise AccessoryError(f'no station at {khz / 1000:g} MHz')
            for key, field in (('station', 'name'), ('text', 'text')):
                if request.get(key) is not None:
                    self.stations[khz][field] = str(request[key])
            if khz == self.khz:
                self.tuned()
            return {}
        if request['cmd'] == 'press':
            if request['button'] not in self.BUTTONS:
                raise AccessoryError(f'unknown button {request["button"]!r}; '
                                     f'use {sorted(self.BUTTONS)}')
            self.session.send(SIMPLE_REMOTE, 0x00, [self.BUTTONS[request['button']]])
            self.session.later(0.15, lambda: self.session.send(SIMPLE_REMOTE, 0x00, [0]))
            return {}
        if request['cmd'] == 'tag':
            return self.tag(request)
        return super().request(request)


def u16(data, at):
    return int.from_bytes(data[at:at + 2], 'big')


def u32(data, at):
    return int.from_bytes(data[at:at + 4], 'big')


def c_string(data):
    return bytes(data).split(b'\0')[0].decode('utf-8', 'replace')


def seconds(request, name, default):
    """A duration of a request. The client waits 40 s for its answer."""
    value = default if request.get(name) is None else float(request[name])
    if not 0 <= value <= MOST_SECONDS:
        raise AccessoryError(f'{name} must be 0 to {MOST_SECONDS} seconds')
    return value


class Speakers(Device):
    """A speaker dock with tone presets: main menu > Speakers > Tone Control."""

    kind = 'speakers'
    lingoes = (GENERAL, SPEAKERS)
    model = 'ipodvm Speakers'
    PRESETS = ('Flat', 'Bass Boost', 'Treble Boost', 'Night')

    def __init__(self, session, presets=None, **_):
        super().__init__(session)
        self.presets = [str(name) for name in (self.PRESETS if presets is None else presets)]
        if len(self.presets) > 255 or any(len(n.encode()) > 120 for n in self.presets):
            raise AccessoryError('at most 255 presets, with names of up to 120 bytes')
        self.current = 0

    def handle(self, lingo, command, data):
        if lingo != SPEAKERS:
            return
        send = self.session.send
        if command == 0x01:
            send(SPEAKERS, 0x02, [self.current])
        elif command == 0x03 and data:          # the iPod's user picks a preset
            known = data[0] < len(self.presets)
            if known:
                self.current = data[0]
            send(SPEAKERS, 0x00, [ACK_OK if known else ACK_BAD_PARAMETER, command])
        elif command == 0x04:
            send(SPEAKERS, 0x05, [len(self.presets)])
        elif command == 0x06 and data and data[0] < len(self.presets):
            send(SPEAKERS, 0x07, data[:1] + self.presets[data[0]].encode() + b'\0')

    def status(self):
        return {'presets': self.presets,
                'preset': self.presets[self.current] if self.presets else None}


class Dock(Device):
    """A car kit or a dock with a remote or a display. Its requests ask the iPod."""

    kind = 'dock'
    MODES = ('display', 'remote', 'transmitter')
    # Bits of the Simple Remote's button packet.
    BUTTONS = {'play-pause': 0, 'volume-up': 1, 'volume-down': 2, 'next': 3, 'prev': 4,
               'next-album': 5, 'prev-album': 6, 'stop': 7, 'play': 8, 'pause': 9,
               'mute': 10, 'next-chapter': 11, 'prev-chapter': 12, 'next-playlist': 13,
               'prev-playlist': 14, 'shuffle': 15, 'repeat': 16, 'menu': 22, 'select': 23,
               'up': 24, 'down': 25}
    CATEGORIES = {'playlists': 1, 'artists': 2, 'albums': 3, 'genres': 4, 'songs': 5,
                  'composers': 6, 'audiobooks': 7, 'podcasts': 8}
    STATES = {0: 'stopped', 1: 'playing', 2: 'paused'}
    REPEAT = {0: 'off', 1: 'one', 2: 'all'}
    BUTTON_REPEAT = 0.05
    MOST_RECORDS = 100          # without a count
    RECORDS_AT_ONCE = 50
    COVER_TIME = 20.0

    def __init__(self, session, mode='display', **_):
        if mode not in self.MODES:
            raise AccessoryError(f'unknown dock {mode!r}; use {list(self.MODES)}')
        super().__init__(session)
        self.mode = mode
        self.model = f'ipodvm {mode.capitalize()} Dock'
        self.lingoes = {'display': (GENERAL, SIMPLE_REMOTE, DISPLAY_REMOTE, EXTENDED),
                        'remote': (GENERAL, SIMPLE_REMOTE, DISPLAY_REMOTE),
                        'transmitter': (GENERAL, TRANSMITTER)}[mode]
        self.attached = False
        self.browsing = mode == 'display'       # whether it should be attached
        self.transmitting = None

    def identifying(self):
        self.attached, self.transmitting = False, None

    def accepted(self):
        if self.browsing:
            self.session.send(GENERAL, 0x05)
            self.attached = True

    def handle(self, lingo, command, data):
        if lingo == TRANSMITTER and command in (0x02, 0x03):
            self.transmitting = command == 0x02

    def status(self):
        state = {'mode': self.mode}
        if self.mode == 'display':
            state['attached'] = self.attached
        if self.mode == 'transmitter':
            state['transmitting'] = self.transmitting
        return state

    def ask(self, lingo, command, data=b'', reply=None):
        return self.session.ask(lingo, command, data, reply)

    def extended(self, command, data=b'', reply=None):
        self.attach()
        return self.ask(EXTENDED, command, data, reply)

    def attach(self):
        """Extended Interface mode: the iPod shows that it is attached."""
        if self.mode != 'display':
            raise AccessoryError('only a display dock can browse')
        self.browsing = True
        if not self.attached:
            self.ask(GENERAL, 0x05)
            self.attached = True

    def request(self, request):
        cmd = request['cmd']
        action = {'press': self.press, 'now-playing': self.now_playing, 'browse': self.browse,
                  'cover': self.cover, 'send': self.send, 'attach': self.attach_request,
                  'detach': self.detach}.get(cmd)
        if not action:
            return super().request(request)
        if not self.session.authenticated:
            raise AccessoryError(f'the iPod has not accepted the {self.kind}: '
                                 f'{self.session.state}')
        return action(request)

    def attach_request(self, request):
        self.attach()

    def detach(self, request):
        self.browsing = False
        if self.attached:
            self.ask(GENERAL, 0x06)
            self.attached = False

    def press(self, request):
        if SIMPLE_REMOTE not in self.lingoes:
            raise AccessoryError('a transmitter has no buttons')
        if request['button'] not in self.BUTTONS:
            raise AccessoryError(f'unknown button {request["button"]!r}; '
                                 f'use {sorted(self.BUTTONS)}')
        bits = (1 << self.BUTTONS[request['button']]).to_bytes(4, 'little')
        until = time.monotonic() + seconds(request, 'hold', 0.15)
        # The iPod lets go of a button by itself when its packet stops coming.
        try:
            while (left := until - time.monotonic()) > 0:
                self.session.send(SIMPLE_REMOTE, 0x00, bits)
                self.session.pause(min(left, self.BUTTON_REPEAT))
        finally:
            self.session.send(SIMPLE_REMOTE, 0x00, bytes(4))

    def now_playing(self, request):
        if DISPLAY_REMOTE not in self.lingoes:
            raise AccessoryError('a transmitter shows no track')

        def info(kind):
            return self.ask(DISPLAY_REMOTE, 0x0c, [kind], 0x0d)[1:]
        status = self.ask(DISPLAY_REMOTE, 0x0f, reply=0x10)
        playing = {'state': self.STATES.get(status[0], status[0])}
        if status[0]:
            index = u32(status, 1)
            playing.update(index=index, length_ms=u32(status, 5), position_ms=u32(status, 9))
            for name, kind in (('title', 5), ('artist', 2), ('album', 3)):
                reply = self.ask(DISPLAY_REMOTE, 0x12,
                                 bytes([kind]) + index.to_bytes(4, 'big') + bytes(2), 0x13)
                playing[name] = c_string(reply[1:])
        volume = info(0x04)
        playing.update(muted=bool(volume[0]), volume=volume[1],
                       shuffle={0: 'off', 1: 'songs', 2: 'albums'}.get(info(0x07)[0]),
                       repeat=self.REPEAT.get(info(0x08)[0]))
        return {'now_playing': playing}

    def browse(self, request):
        """List a category, below the entries picked in the categories before it."""
        path = list(request.get('path') or [])
        self.extended(0x16)                             # ResetDBSelection
        for name, index in path:
            self.extended(0x17, bytes([self.category(name)]) + int(index).to_bytes(4, 'big'))
        if request.get('play') is not None:
            self.extended(0x28, int(request['play']).to_bytes(4, 'big'))
            return {}
        category = self.category(request['category'])
        count = u32(self.extended(0x18, [category], 0x19), 0)
        start = int(request.get('start') or 0)
        wanted = request.get('count')
        end = min(count, start + (self.MOST_RECORDS if wanted is None else int(wanted)))
        records = []
        for at in range(start, end, self.RECORDS_AT_ONCE):
            names, many = {}, min(end - at, self.RECORDS_AT_ONCE)

            def complete(replies):
                names.update((u32(reply, 0), c_string(reply[4:])) for reply in replies)
                return all(index in names for index in range(at, at + many))
            data = bytes([category]) + at.to_bytes(4, 'big') + many.to_bytes(4, 'big')
            self.session.ask_all(EXTENDED, 0x1a, data, 0x1b, complete)
            records += [{'index': index, 'name': names[index]} for index in range(at, at + many)]
        return {'category': request['category'], 'total': count, 'records': records}

    def category(self, name):
        if name not in self.CATEGORIES:
            raise AccessoryError(f'unknown category {name!r}; use {list(self.CATEGORIES)}')
        return self.CATEGORIES[name]

    def cover(self, request):
        """The largest cover of the playing track, as RGB565 rows."""
        if DISPLAY_REMOTE not in self.lingoes:
            raise AccessoryError('a transmitter shows no covers')
        listed = self.ask(DISPLAY_REMOTE, 0x16, reply=0x17)
        formats = [(u16(listed, at + 3) * u16(listed, at + 5), u16(listed, at), listed[at + 2])
                   for at in range(0, len(listed) - 6, 7)]
        formats = [f for f in formats if f[2] in (2, 3)]
        if not formats:
            raise AccessoryError('the iPod offers no cover format')
        status = self.ask(DISPLAY_REMOTE, 0x0f, reply=0x10)
        if not status[0]:
            raise AccessoryError('nothing is playing')

        def complete(replies):
            first = replies[0]
            size = u16(first, 5) * u32(first, 15)
            return len(first) - 19 + sum(len(r) - 2 for r in replies[1:]) >= size
        replies = self.session.ask_all(
            DISPLAY_REMOTE, 0x18, status[1:5] + max(formats)[1].to_bytes(2, 'big') + bytes(4),
            0x19, complete, self.COVER_TIME)
        first = replies[0]
        pixels = first[19:] + b''.join(reply[2:] for reply in replies[1:])
        return {'cover': {'width': u16(first, 3), 'height': u16(first, 5), 'row': u32(first, 15),
                          'little_endian': first[2] == 2, 'pixels': pixels.hex()}}

    def send(self, request):
        """Any packet. Returns what the iPod sends in the time after it."""
        session = self.session
        lingo, command = int(request['lingo']), int(request['command'])
        data = bytes.fromhex(request.get('data') or '')
        wait = seconds(request, 'wait', 1.0)
        heard = session.heard = []
        try:
            session.send(lingo, command, data)
            session.pause(wait)
        finally:
            session.heard = None
        return {'replies': [{'lingo': lingo, 'command': command, 'data': data.hex()}
                            for lingo, command, data in heard]}


class TVCable(Device):
    """A TV cable. The picture is the machine's tv-cable property."""

    kind = 'tv'
    lingoes = (GENERAL,)
    # SetiPodPreferences, class 8: what the video goes out through.
    SIGNALS = {'composite': 1, 's-video': 2, 'component': 3}
    # The firmware compares the name with those of Apple's two AV cables.
    MODELS = {'component': 'Apple Component AV Cable'}

    def __init__(self, session, signal='composite', **_):
        if signal not in self.SIGNALS:
            raise AccessoryError(f'unknown cable {signal!r}; use {list(self.SIGNALS)}')
        super().__init__(session)
        self.signal = signal
        self.model = self.MODELS.get(signal, 'Apple Composite AV Cable')

    def connect(self):
        self.session.set_property('tv-cable', True)

    def disconnect(self):
        self.session.set_property('tv-cable', False)

    def accepted(self):
        self.session.send(GENERAL, 0x2b, [8, self.SIGNALS[self.signal], 0])

    def status(self):
        return {'signal': self.signal}


KINDS = {'radio': Tuner, 'microphone': Microphone, 'dock': Dock, 'tv': TVCable,
         'speakers': Speakers}


# ---- the session -----------------------------------------------------------

class Session:
    """One plugged-in accessory: the General lingo, timers and the daemon."""

    INFO = {4: bytes([1, 0, 0]), 5: bytes([1, 0, 0])}

    # headunit.py has its own.
    SOCKET, PID_FILE, LOG = 'accessory.sock', 'accessory.pid', 'accessory.log'

    def __init__(self, run, kind, options):
        self.run = Path(run)
        self.lock = threading.RLock()
        self.changed = threading.Condition(self.lock)
        self.waiting = None             # the open question of ask_all
        self.heard = None               # packets, while a raw request listens
        self.stop = threading.Event()
        self.timers = []                # [due, name, function]
        self.host = queue.Queue()       # calls for the QMP thread
        self.wanted_sound = None
        self.current_sound = None       # what the line-in has
        self.line = None                # serialhost.Accessory once connected
        self.parser = Parser()
        self.state = 'waiting for the iPod'
        self.authenticated = False
        self.signature = None           # who accepts the signature
        self.accept = False             # the signature check is to be skipped
        self.accepting = False          # it is
        self.info_asked = False         # the iPod waits for command 15
        self.identified_at = 0.0
        self.error = None
        self.device = KINDS[kind](self, **options)

    def log(self, text):
        print(f'{time.strftime("%H:%M:%S")} {text}', flush=True)

    # -- for the devices

    def send(self, lingo, command, data=b''):
        if not self.line:
            return
        self.log(f'acc  {lingo:02x} {command:02x} {bytes(data).hex(" ")}')
        if lingo == EXTENDED:           # its commands have two bytes
            data, command = bytes([command]) + bytes(data), 0
        self.line.send(packet(lingo, command, data))

    def ask(self, lingo, command, data=b'', reply=None):
        """Send a question and return its answer, or wait for the acknowledgement
        of a command that has none."""
        return self.ask_all(lingo, command, data, reply, bool)[0]

    def ask_all(self, lingo, command, data, reply, complete, timeout=ANSWER_TIME):
        """The same for an answer in several packets, until complete(answers).
        `timeout` is the longest gap between two of them. For client requests:
        it lets go of the lock while it waits."""
        question = self.waiting = {'lingo': lingo, 'command': command, 'reply': reply,
                                   'answers': [], 'refused': None}
        try:
            self.send(lingo, command, data)
            answered = 0
            while (self.pause(timeout, lambda: question['refused'] is not None or
                              len(question['answers']) > answered) and
                   question['refused'] is None and not complete(question['answers'])):
                answered = len(question['answers'])
        finally:
            self.waiting = None
        what = f'command {lingo:02x} {command:02x}'
        if question['refused'] is not None:
            status = question['refused']
            raise AccessoryError(f'the iPod refused {what}: '
                                 f'{ACK_NAMES.get(status, f"status {status}")}')
        if not question['answers'] or not complete(question['answers']):
            raise AccessoryError(f'the iPod did not answer {what}; see {self.LOG}')
        return question['answers']

    def pause(self, timeout, done=lambda: False):
        """Let go of the lock until `done` or the timeout; returns done()."""
        end = time.monotonic() + timeout
        while not done():
            left = end - time.monotonic()
            if left <= 0:
                return False
            self.changed.wait(min(left, STOP_POLL))
            if self.stop.is_set():
                raise AccessoryError(f'the {self.device.kind} was unplugged')
        return True

    def notice(self, lingo, command, data):
        """Give a packet to whoever waits for it."""
        if self.heard is not None:
            self.heard.append((lingo, command, data))
        question = self.waiting
        if not question or question['lingo'] != lingo:
            return
        if command == question['reply']:
            question['answers'].append(data)
        elif (command == ACK_COMMAND.get(lingo) and len(data) >= 2 and
                data[-1 if lingo == EXTENDED else 1] == question['command']):
            if data[0] == ACK_OK and question['reply'] is None:
                question['answers'].append(data)
            elif data[0] not in (ACK_OK, ACK_PENDING):
                question['refused'] = data[0]
        else:
            return
        self.changed.notify_all()

    def later(self, seconds, function, name=None):
        self.timers.append([time.monotonic() + seconds, name, function])

    def cancel(self, name):
        self.timers = [t for t in self.timers if t[1] != name]

    def play(self, sound):
        """Put `sound` on the line-in, soon. Only the last one counts."""
        self.wanted_sound = sound
        self.host.put(None)

    def check_sound(self, sound):
        """Raise unless the machine takes `sound`. The host thread then puts the
        wanted sound back."""
        self.current_sound = None
        try:
            self.set_sound(sound)
        except core.Failure as error:
            raise AccessoryError(str(error))
        finally:
            self.current_sound = None
            self.host.put(None)

    def set_sound(self, sound):
        self.set_property('line-in', sound)

    def set_property(self, name, value):
        with core.QMP(self.run) as qmp:
            qmp.execute('qom-set', {'path': '/machine', 'property': name, 'value': value})

    # -- the General lingo

    def identify(self):
        self.identified_at = time.monotonic()
        self.authenticated = False
        self.accept = self.info_asked = False
        self.state = 'identifying'
        self.device.identifying()
        lingoes = sum(1 << lingo for lingo in self.device.lingoes)
        # A leading FF lets the iPod measure the rate.
        self.line.send(b'\xff')
        self.send(GENERAL, 0x13, lingoes.to_bytes(4, 'big') + OPTIONS.to_bytes(4, 'big') +
                  self.device.key.to_bytes(4, 'big'))

    def general(self, command, data):
        if command == 0x00:                     # RequestIdentify
            self.identify()
        elif command == 0x02 and len(data) >= 2:
            if data[1] == 0x13:
                self.state = ('identified' if data[0] in (ACK_OK, ACK_PENDING) else
                              f'refused (status {data[0]})')
        elif command == 0x14:                   # GetDevAuthenticationInfo
            # The host thread answers once the signature check is skipped.
            self.state = 'authenticating'
            self.accept = self.info_asked = True
            self.cancel('authentication')
            self.later(AUTHENTICATION_TIME, self.end_authentication, 'authentication')
            self.host.put(None)
        elif command == 0x17:                   # GetDevAuthenticationSignature
            self.send(GENERAL, 0x18, bytes(20))
        elif command == 0x19 and data:
            self.authenticated = data[0] == ACK_OK
            self.state = 'ready' if self.authenticated else \
                f'authentication refused (status {data[0]})'
            self.cancel('authentication')
            self.end_authentication()
            if self.authenticated:
                self.device.accepted()
        elif command == 0x27 and data:          # GetAccessoryInfo
            self.accessory_info(data[0])

    def end_authentication(self):
        self.accept = self.info_asked = False
        self.host.put(None)

    def accessory_info(self, kind):
        texts = {1: self.device.model, 6: 'ipodvm', 7: self.device.model, 8: '0001'}
        if kind == 0:
            reply = 0xf3.to_bytes(4, 'big')
        elif kind in texts:
            reply = texts[kind].encode() + b'\0'
        elif kind in self.INFO:
            reply = self.INFO[kind]
        else:
            self.send(GENERAL, 0x02, [ACK_BAD_PARAMETER, 0x27])
            return
        self.send(GENERAL, 0x28, bytes([kind]) + reply)

    # -- threads

    def host_loop(self):
        """QMP calls. Another client can hold QMP for a while, so they do not
        run on the serial thread."""
        while not self.stop.is_set():
            try:
                self.host.get(timeout=LINE_POLL)
            except queue.Empty:
                pass
            if self.stop.is_set():
                return
            errors = []
            # Each on its own: a sound that fails must not keep the iPod waiting.
            for step in (self.update_accept, self.update_sound, self.watch_line):
                try:
                    step()
                except (core.Failure, SerialError, OSError) as error:
                    errors.append(str(error))
            self.error = '; '.join(errors) or None

    def update_sound(self):
        sound = self.wanted_sound
        if sound is not None and sound != self.current_sound:
            self.current_sound = sound
            try:
                self.set_sound(sound)
            except BaseException:
                self.current_sound = None
                raise

    def update_accept(self):
        accept = self.accept
        if accept != self.accepting:
            if accept:
                self.accepting = None       # if this fails, it still has to be undone
            decides = core.iap_accept(self.run, accept)
            self.accepting = accept
            if accept:
                self.signature = decides
                self.log(f'signature check: {decides}')
        with self.lock:
            if self.info_asked and self.accepting:
                self.info_asked = False
                self.send(GENERAL, 0x15, [1, 0])

    def watch_line(self):
        """Identify whenever the iPod waits for a new accessory: after a plug, a
        restart and a wake, when it measures the line's rate again."""
        uart = self.line.status()['uart']
        armed = uart['rx'] == 'on' and uart['autobaud'] == 'armed'
        with self.lock:
            now = time.monotonic()
            if not armed:
                self.armed_since = None
                return
            self.armed_since = self.armed_since or now
            if (now - self.armed_since >= LINE_POLL and
                    now - self.identified_at >= IDENTIFY_RETRY):
                self.log('iPod waits for an accessory')
                self.parser = Parser()
                self.timers = []
                self.device.reset()
                self.identify()

    armed_since = None

    def serial_loop(self):
        while not self.stop.is_set():
            try:
                data = self.line.sock.recv(4096)
            except (TimeoutError, socket.timeout):
                data = None
            except OSError:
                break
            if data == b'':
                self.log('QEMU closed the serial line')
                break
            with self.lock:
                try:
                    self.take(data or b'')
                    self.run_timers()
                except OSError as error:
                    self.log(f'serial line: {error}')
                    break
        self.stop.set()

    def take(self, data):
        """Handle the iAP1 packets in received bytes."""
        for lingo, command, payload in self.parser.feed(data):
            if lingo == EXTENDED and payload:
                command, payload = payload[0], payload[1:]
            shown = payload[:LOG_BYTES].hex(' ')
            if len(payload) > LOG_BYTES:
                shown += f' ... {len(payload)} bytes'
            self.log(f'iPod {lingo:02x} {command:02x} {shown}')
            if lingo == GENERAL:
                self.general(command, payload)
            else:
                self.device.handle(lingo, command, payload)
            self.notice(lingo, command, payload)

    def run_timers(self):
        now = time.monotonic()
        due = [t for t in self.timers if t[0] <= now]
        self.timers = [t for t in self.timers if t[0] > now]
        for _, _, function in sorted(due, key=lambda t: t[0]):
            function()

    def handle(self, request):
        if request.get('cmd') == 'unplug':
            self.stop.set()
            return {}
        answer = None
        if request.get('cmd') != 'status':
            answer = self.device.request(request)
        return {**(answer or {}), 'accessory': self.device.kind, 'state': self.state,
                'authenticated': self.authenticated, 'signature': self.signature,
                **({'error': self.error} if self.error else {}), **self.device.status()}

    def open(self):
        """Connect to the machine's end of the line."""
        self.line = Accessory(self.run, RATE, '8N1', 500000)
        self.line.sock.settimeout(0.02)

    def loops(self):
        return self.host_loop, self.serial_loop

    def plug_in(self):
        self.line.plug()

    def serve(self):
        path = self.run / self.SOCKET
        path.unlink(missing_ok=True)
        (self.run / self.PID_FILE).write_text(str(os.getpid()))
        self.open()
        for signum in (signal.SIGTERM, signal.SIGINT):
            signal.signal(signum, lambda *_: self.stop.set())
        threads = [threading.Thread(target=loop, daemon=True)
                   for loop in self.loops()]
        try:
            for sound in self.device.sounds():
                self.check_sound(sound)
            self.device.reset()
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(str(path))
            server.listen(4)
            server.settimeout(0.2)
            self.device.connect()
            self.plug_in()
            for thread in threads:
                thread.start()
            self.log(f'{self.device.kind} plugged in')
            while not self.stop.is_set():
                try:
                    conn, _ = server.accept()
                except socket.timeout:
                    continue
                with conn, conn.makefile('rwb', buffering=0) as stream:
                    try:
                        conn.settimeout(CLIENT_TIMEOUT)
                        request = json.loads(stream.readline())
                        with self.lock:
                            reply = {'ok': True, **self.handle(request)}
                    except Exception as error:      # keep the accessory in
                        self.log(f'{type(error).__name__}: {error}')
                        reply = {'ok': False, 'error': str(error) or type(error).__name__}
                    try:
                        # An unbuffered write can stop halfway through a cover.
                        conn.sendall(json.dumps(reply).encode() + b'\n')
                    except OSError as error:
                        self.log(f'client went away: {error}')
        finally:
            self.stop.set()
            self.host.put(None)
            for thread in threads:
                if thread.is_alive():
                    thread.join()
            self.unplug()
            path.unlink(missing_ok=True)
            (self.run / self.PID_FILE).unlink(missing_ok=True)
            self.log('unplugged')

    def unplug(self):
        """Undo everything."""
        self.undo(lambda: self.set_sound('silence'), self.device.disconnect,
                  self.line.unplug, lambda: core.iap_accept(self.run, False))
        self.line.close()

    def undo(self, *steps):
        """Another client can hold QMP, so each step is tried until it works or
        the VM is gone."""
        for step in steps:
            while True:
                try:
                    step()
                    break
                except (core.Failure, SerialError, OSError) as error:
                    self.log(f'unplug: {error}')
                    if not core.vm_pid(self.run):
                        break
                    time.sleep(0.5)


def call(run, request, timeout=40.0):
    """Send one request to the run's accessory and return its reply."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    with sock:
        sock.connect(str(Path(run) / 'accessory.sock'))
        with sock.makefile('rwb', buffering=0) as stream:
            stream.write(json.dumps(request).encode() + b'\n')
            line = stream.readline()
    if not line:
        raise AccessoryError('the accessory closed the connection; see accessory.log')
    reply = json.loads(line)
    if not reply.pop('ok'):
        raise AccessoryError(reply['error'])
    return reply


if __name__ == '__main__':
    if len(sys.argv) != 5 or sys.argv[1] != 'serve' or sys.argv[3] not in KINDS:
        sys.exit('usage: accessory.py serve RUN_DIRECTORY ' + '|'.join(KINDS) + ' OPTIONS_JSON')
    try:
        Session(sys.argv[2], sys.argv[3], json.loads(sys.argv[4])).serve()
    except (AccessoryError, SerialError, core.Failure, OSError) as error:
        (Path(sys.argv[2]) / 'accessory.pid').unlink(missing_ok=True)
        sys.exit(f'accessory: {error}')
