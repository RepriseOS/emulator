"""Accessories for the emulated iPod's dock connector: Apple's Radio Remote
and a dock microphone.

Both speak iAP over the dock serial line (serialhost.py) and play into the
line-in (the machine's line-in property). An accessory outlives any one CLI
call, so a small daemon plays it (`python3 accessory.py serve <run> <kind>`).
It listens on the run's accessory.sock for one JSON request per line and
answers with one JSON line. core.py starts it on `radio plug` and
`mic plug --dock`. Every packet goes to the run's accessory.log.

AUTHENTICATION. The iPod only opens the tuner and microphone lingos to an
accessory that signs a challenge with a key from Apple's authentication chip.
This accessory has no such key and sends an empty signature. While the iPod
authenticates it, core.iap_accept replaces the firmware's two calls of its
signature check with "accepted"; the calls are back right after. The rest of the handshake runs as with a real
accessory. The signature check itself is not tested.

SOURCES
  Tuner packets, capability bits and seek modes: Rockbox's
    apps/iap/iap-lingo7.c and firmware/drivers/tuner/ipod_remote_tuner.c by
    Laurent Gautier, GPL-2.0-or-later. Protocol facts, no code. Lengths and
    the packets the iPod accepts: static disassembly of firmware 2.0.5
    (0x08189cf8, 0x0818a654).
  Microphone packets: static disassembly of firmware 2.0.5 (0x081cd2bc,
    0x081cd4b4).
  Skipping the signature check at its call sites: the idea of RepriseOS's
    iap-auth-bypass extension by RaduTek, GPL-3.0-only. No code.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import json
import os
from pathlib import Path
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
AUTHENTICATION_TIME = 10.0  # s until an unfinished authentication is given up
CLIENT_TIMEOUT = 5.0        # s for a client to send its request

GENERAL, MICROPHONE, SIMPLE_REMOTE, TUNER = 0, 1, 2, 7
ACK_OK, ACK_BAD_PARAMETER = 0, 4
ACK_PENDING = 6

# IdentifyDeviceLingoes options: authenticate right after identifying, and
# draw more than the low-power limit only while in use.
OPTIONS = 0x2 | 0x4
# The authentication chip's ID: 0x100 stands for version 1.0, which signs
# without a certificate. The iPod refuses 0, and wants a certificate for 0x200.
DEVICE_ID = 0x100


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


# ---- the two accessories ---------------------------------------------------

class Device:
    """What a dock accessory adds to the General lingo. Runs on the serial thread."""

    kind = ''
    lingoes = ()
    model = ''

    def __init__(self, session):
        self.session = session

    def reset(self):
        """Power-on state."""

    def sounds(self):
        """Every sound it may play, to check before it goes in."""
        return []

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

    def __init__(self, session, stations=None, **_):
        super().__init__(session)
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

    def status(self):
        station = self.station
        return {'power': self.power, 'mhz': self.khz / 1000, 'band': self.BANDS[self.band],
                'signal': self.signal(), 'station': station and dict(station),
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
        return super().request(request)


KINDS = {'radio': Tuner, 'microphone': Microphone}


# ---- the session -----------------------------------------------------------

class Session:
    """One plugged-in accessory: the General lingo, timers and the daemon."""

    INFO = {4: bytes([1, 0, 0]), 5: bytes([1, 0, 0])}

    def __init__(self, run, kind, options):
        self.run = Path(run)
        self.lock = threading.RLock()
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
        self.line.send(packet(lingo, command, data))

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
        with core.QMP(self.run) as qmp:
            qmp.execute('qom-set', {'path': '/machine', 'property': 'line-in',
                                    'value': sound})

    # -- the General lingo

    def identify(self):
        self.identified_at = time.monotonic()
        self.authenticated = False
        self.accept = self.info_asked = False
        self.state = 'identifying'
        lingoes = sum(1 << lingo for lingo in self.device.lingoes)
        # A leading FF lets the iPod measure the rate.
        self.line.send(b'\xff')
        self.send(GENERAL, 0x13, lingoes.to_bytes(4, 'big') + OPTIONS.to_bytes(4, 'big') +
                  DEVICE_ID.to_bytes(4, 'big'))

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
            for step in (self.update_accept, self.update_sound,
                         lambda: self.watch_line(self.line.status())):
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
            decides = core.iap_accept(self.run, accept)
            self.accepting = accept
            if accept:
                self.signature = decides
                self.log(f'signature check: {decides}')
        with self.lock:
            if self.info_asked and self.accepting:
                self.info_asked = False
                self.send(GENERAL, 0x15, [1, 0])

    def watch_line(self, status):
        """Identify whenever the iPod waits for a new accessory: after a plug, a
        restart and a wake, when it measures the line's rate again."""
        uart = status['uart']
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
                    for lingo, command, payload in self.parser.feed(data or b''):
                        self.log(f'iPod {lingo:02x} {command:02x} {payload.hex(" ")}')
                        if lingo == GENERAL:
                            self.general(command, payload)
                        else:
                            self.device.handle(lingo, command, payload)
                    now = time.monotonic()
                    due = [t for t in self.timers if t[0] <= now]
                    self.timers = [t for t in self.timers if t[0] > now]
                    for _, _, function in sorted(due, key=lambda t: t[0]):
                        function()
                except OSError as error:
                    self.log(f'serial line: {error}')
                    break
        self.stop.set()

    def handle(self, request):
        if request.get('cmd') == 'unplug':
            self.stop.set()
            return {}
        if request.get('cmd') != 'status':
            self.device.request(request)
        return {'accessory': self.device.kind, 'state': self.state,
                'authenticated': self.authenticated, 'signature': self.signature,
                **({'error': self.error} if self.error else {}), **self.device.status()}

    def serve(self):
        path = self.run / 'accessory.sock'
        path.unlink(missing_ok=True)
        (self.run / 'accessory.pid').write_text(str(os.getpid()))
        self.line = Accessory(self.run, RATE, '8N1', 500000)
        self.line.sock.settimeout(0.02)
        for signum in (signal.SIGTERM, signal.SIGINT):
            signal.signal(signum, lambda *_: self.stop.set())
        threads = [threading.Thread(target=loop, daemon=True)
                   for loop in (self.host_loop, self.serial_loop)]
        try:
            for sound in self.device.sounds():
                self.check_sound(sound)
            self.device.reset()
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(str(path))
            server.listen(4)
            server.settimeout(0.2)
            self.line.plug()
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
                        stream.write(json.dumps(reply).encode() + b'\n')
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
            (self.run / 'accessory.pid').unlink(missing_ok=True)
            self.log('unplugged')

    def unplug(self):
        """Undo everything. Another client can hold QMP, so each step is tried
        until it works or the VM is gone."""
        for step in (lambda: self.set_sound('silence'), self.line.unplug,
                     lambda: core.iap_accept(self.run, False)):
            while True:
                try:
                    step()
                    break
                except (core.Failure, SerialError, OSError) as error:
                    self.log(f'unplug: {error}')
                    if not core.vm_pid(self.run):
                        break
                    time.sleep(0.5)
        self.line.close()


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
        sys.exit('usage: accessory.py serve RUN_DIRECTORY radio|microphone OPTIONS_JSON')
    try:
        Session(sys.argv[2], sys.argv[3], json.loads(sys.argv[4])).serve()
    except (AccessoryError, SerialError, core.Failure, OSError) as error:
        (Path(sys.argv[2]) / 'accessory.pid').unlink(missing_ok=True)
        sys.exit(f'accessory: {error}')
