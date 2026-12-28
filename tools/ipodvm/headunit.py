# SPDX-License-Identifier: GPL-2.0-or-later
"""A car on the emulated iPod's USB cable: iAP over HID reports, and the
iPod's digital audio.

Like usbhost.py it is a daemon that holds the machine's USB host link
(`python3 headunit.py serve <run> <options>`), with the same socket and pid
file, so `usb status` and `usb unplug` find it. core.py starts it on
`car plug`.

The car picks the iPod's configuration with a HID interface. Control transfers,
HID reports and audio packets share the link one request at a time, as a host
controller interleaves them. Audio goes to usb-audio.wav in the run directory.
Every connection and sample rate gets a file of its own: usb-audio-2.wav, ...

iAP1 is the dock's protocol (accessory.py) with lingo 10 for the sample rate.
iAP2 needs RepriseOS's iAP2 Accessories extension. A car that finds no iAP2
goes on with iAP1.

SOURCES
  iAP2 link, messages and parameters: RepriseOS's iAP2 Accessories extension
    (github.com/RepriseOS/extensions, GPL-3.0-only), which builds on
    RevisionOS Car Audio by 0xAu and PodBox by AnthonyF. Protocol facts, no
    code.
  Digital Audio packets: static disassembly of firmware 2.0.5 (0x081e7aec).
"""

import json
from pathlib import Path
import queue
import struct
import sys
import time
import wave

sys.path.insert(0, str(Path(__file__).resolve().parent))
import accessory  # noqa: E402
from accessory import (AccessoryError, DISPLAY_REMOTE, Dock, EXTENDED, GENERAL,  # noqa: E402
                       KINDS, Session, SIMPLE_REMOTE)
import core  # noqa: E402
from usbhost import Host, Link, NODEV, OK, USBError  # noqa: E402

DIGITAL_AUDIO = 10
HID_IN, AUDIO_IN = 0x83, 0x81
# The iPod takes a car only if it offers 32, 44.1 and 48 kHz.
RATES = (32000, 44100, 48000)
AUDIO_LAG = 0.1             # s the reader may fall behind and still catch up
CONNECT_TIME = 10.0         # s for the iPod to show up on the bus
RETRY_TIME = 2.0            # s between two attempts to enumerate
SETTLE = 0.3                # s after the configuration, before the first packet

DETECT = bytes.fromhex('ff550200ee10')
DETECT_TRIES, DETECT_TIME = 3, 1.0
SYN, ACK = 0x80, 0x40
CONTROL_SESSION = 1
RATE_CODES = (8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000)


# ---- USB --------------------------------------------------------------------

def report_sizes(descriptor):
    """{report ID: bytes} of the output and of the input reports in a HID report
    descriptor, without the ID."""
    outputs, inputs = {}, {}
    report, count, bits, at = 0, 0, 0, 0
    while at < len(descriptor):
        prefix = descriptor[at]
        length = (0, 1, 2, 4)[prefix & 3]
        value = int.from_bytes(descriptor[at + 1:at + 1 + length], 'little')
        kind = prefix & 0xfc
        if kind == 0x84:
            report = value
        elif kind == 0x94:
            count = value
        elif kind == 0x74:
            bits = value
        elif kind in (0x80, 0x90):
            sizes = inputs if kind == 0x80 else outputs
            sizes[report] = sizes.get(report, 0) + count * bits // 8
        at += 1 + length
    return outputs, inputs


def hid_interface(config):
    """(interface number, report descriptor length) of the HID interface."""
    at, number = 0, None
    while at + 2 <= len(config) and config[at]:
        if config[at + 1] == 4:
            number = config[at + 2] if config[at + 5] == 3 else None
        elif config[at + 1] == 0x21 and number is not None:
            return number, config[at + 7] | config[at + 8] << 8
        at += config[at]
    return None


class Cable:
    """The car's end of the cable, with the calls Session makes on a line."""

    def __init__(self, run):
        self.link = Link(Path(run) / 'usb.sock')
        self.host = Host(self.link)
        self.jobs = queue.Queue()       # for the control endpoint's thread
        self.ready = False
        self.report, self.partial = b'', b''        # what of a report and a message is in
        self.interface, self.reports, self.inputs = 0, {}, {}

    def send(self, data):
        if data != b'\xff':             # it measures a serial line's rate
            self.jobs.put(lambda: self.write(data))

    def close(self):
        self.link.close()

    def wait_connected(self, stop):
        deadline = time.monotonic() + CONNECT_TIME
        while not self.link.query()['connected']:
            if stop.wait(0.05) or time.monotonic() > deadline:
                raise USBError('the iPod kept D+ low: no USB connection')

    def enumerate(self):
        """Reset, address and the configuration with the HID interface."""
        control = self.host.control
        self.link.reset()
        control(0x80, 6, 0x100, 0, length=64)
        self.link.reset()
        control(0x00, 5, 1)
        time.sleep(0.002)
        device = control(0x80, 6, 0x100, 0, length=18)
        for index in range(device[17]):
            head = control(0x80, 6, 0x200 | index, 0, length=9)
            config = control(0x80, 6, 0x200 | index, 0, length=head[2] | head[3] << 8)
            found = hid_interface(config)
            if found:
                self.interface = found[0]
                control(0x00, 9, config[5])
                self.reports, self.inputs = report_sizes(
                    control(0x81, 6, 0x2200, found[0], length=found[1]))
                break
        else:
            raise USBError('the iPod offers no HID interface')
        if not self.reports:
            raise USBError('the HID interface has no output reports')
        self.report, self.partial = b'', b''
        self.ready = True

    def stream(self, rate):
        """Digital audio at `rate`; None stops it."""
        self.host.control(0x01, 11, 1 if rate else 0, 1)
        if rate:
            self.host.control(0x22, 1, 0x0100, AUDIO_IN, data=rate.to_bytes(3, 'little'))

    def write(self, data):
        """One message in output reports: ID, position in the message, data."""
        sizes = sorted(self.reports.items(), key=lambda item: item[1])
        first = True
        while True:
            report, size = next((item for item in sizes if item[1] > len(data)), sizes[-1])
            piece, data = data[:size - 1], data[size - 1:]
            position = (0 if first else 1) | (2 if data else 0)
            self.host.control(0x21, 9, 0x0200 | report, self.interface,
                              data=bytes([report, position]) + piece.ljust(size - 1, b'\0'))
            first = False
            if not data:
                return

    def read(self):
        """The next whole message, or None."""
        status, data = self.link.request('I', HID_IN, length=1024)
        if status != OK:
            return None
        # A long report comes in several transfers.
        self.report += data
        size = self.inputs.get(self.report[0], 0) + 1 if self.report else 0
        if len(self.report) < size:
            return None
        report, self.report = self.report, b''
        if len(report) < 3:
            return None
        if not report[1] & 1:
            self.partial = b''
        self.partial += report[2:]
        if report[1] & 2:
            return None
        message, self.partial = self.partial, b''
        return message


class Recorder:
    """The digital audio: reads one packet per millisecond into WAV files."""

    def __init__(self, run, link):
        self.run, self.link = Path(run), link
        self.rate, self.file, self.path = None, None, None
        self.packets, self.frames = 0, 0

    def start(self, rate):
        """Called on the audio thread."""
        if rate == self.rate:
            return
        self.stop()
        if rate:
            self.path, number = self.run / 'usb-audio.wav', 1
            while self.path.exists():
                number += 1
                self.path = self.run / f'usb-audio-{number}.wav'
            self.file = wave.open(str(self.path), 'wb')
            self.file.setnchannels(2)
            self.file.setsampwidth(2)
            self.file.setframerate(rate)
            self.rate = rate
            self.packets, self.frames = 0, 0

    def stop(self):
        if self.file:
            self.file.close()
        self.rate, self.file = None, None

    def run_for(self, seconds):
        """Read what is due for a while. The iPod holds a packet until it is
        read, so a late reader loses nothing."""
        due, end = time.monotonic(), time.monotonic() + seconds
        batch = bytearray()
        while time.monotonic() < end:
            wait = due - time.monotonic()
            if wait > 0:
                time.sleep(wait)
            elif wait < -AUDIO_LAG:
                due = time.monotonic()
            status, data = self.link.request('I', AUDIO_IN, length=1024)
            if status == NODEV:
                time.sleep(0.05)        # until the control thread notices
                break
            if status != OK:
                time.sleep(0.0003)      # not armed yet: ask again, still due
                continue
            due += 0.001
            self.packets += 1
            batch += data
        self.frames += len(batch) // 4
        self.file.writeframes(bytes(batch[:len(batch) & ~3]))

    def status(self):
        return {'rate': self.rate, 'packets': self.packets, 'frames': self.frames,
                'file': str(self.path) if self.path else None}


# ---- iAP2 -------------------------------------------------------------------

def param(number, value=b''):
    return struct.pack('>HH', len(value) + 4, number) + value


def params(data):
    """[(number, value)] of a message or a group."""
    found = []
    while len(data) >= 4:
        length, number = struct.unpack_from('>HH', data)
        if not 4 <= length <= len(data):
            break
        found.append((number, data[4:length]))
        data = data[length:]
    return found


def text(value):
    return value.encode() + b'\0'


def checksum(data):
    return bytes([-sum(data) & 0xff])


def link_packet(control, sequence, acknowledged, session=0, payload=b''):
    length = 9 + (len(payload) + 1 if payload else 0)
    head = struct.pack('>BBHBBBB', 0xff, 0x5a, length, control, sequence, acknowledged,
                       session)
    return head + checksum(head) + (payload + checksum(payload) if payload else b'')


class Phone:
    """The iAP2 link and its control session, from the car's side."""

    # Version 1, 5 packets in flight of at most 2000 bytes, timers of 2 s and
    # 100 ms, 30 repeats, 3 packets per acknowledgement, one control session.
    LINK = bytes([1, 5]) + struct.pack('>HHH', 2000, 2000, 100) + bytes([30, 3, 1, 0, 1])
    BUTTONS = {'play-pause': 0xcd, 'play': 0xb0, 'pause': 0xb1, 'next': 0xb5, 'prev': 0xb6,
               'stop': 0xb7, 'fast-forward': 0xb3, 'rewind': 0xb4, 'volume-up': 0xe9,
               'volume-down': 0xea, 'shuffle': 0xb9, 'repeat': 0xbc}
    # One consumer usage per report, 16 bits.
    HID = bytes.fromhex('050c0901a1011500' '26ff03' '1900' '2aff03' '7510' '9501' '8100' 'c0')
    COMPONENT = b'\0\1'
    SENDS = (0x5000, 0x5002, 0x6800, 0x6802, 0x6803, 0xda00, 0xda02)
    TAKES = (0x5001, 0x6801, 0xda01)
    TITLE, DURATION, ALBUM, ARTIST = 1, 4, 6, 12
    STATE, POSITION, SHUFFLE, REPEAT = 0, 1, 5, 6

    def __init__(self, session):
        self.session = session
        self.sequence, self.peer = 0x10, None
        self.stream = b''
        self.up = False
        self.item, self.playback, self.position_at = {}, {}, 0.0

    def start(self):
        self.session.line.send(link_packet(SYN, self.sequence, 0, 0, self.LINK))

    def message(self, number, data=b''):
        self.session.log(f'car  {number:04x} {data[:accessory.LOG_BYTES].hex(" ")}')
        body = struct.pack('>HHH', 0x4040, len(data) + 6, number) + data
        self.sequence = (self.sequence + 1) & 0xff
        self.session.line.send(link_packet(ACK, self.sequence, self.peer, CONTROL_SESSION, body))

    def packet(self, data):
        """One link packet from the iPod."""
        if len(data) < 9 or sum(data[:9]) & 0xff:
            return
        length, control, sequence, _, number = struct.unpack_from('>HBBBB', data, 2)
        payload = data[9:length - 1] if length > 9 else b''
        if control & SYN:
            self.peer, self.up = sequence, True
            self.session.state = 'authenticating'
            self.session.line.send(link_packet(ACK, self.sequence, self.peer))
            return
        if not payload or self.peer is None:
            return
        fresh = sequence == (self.peer + 1) & 0xff
        if fresh:
            self.peer = sequence
        self.session.line.send(link_packet(ACK, self.sequence, self.peer))
        if fresh and number == CONTROL_SESSION:
            self.stream += payload
            while len(self.stream) >= 6:
                size, name = struct.unpack_from('>HH', self.stream, 2)
                if self.stream[:2] != b'\x40\x40' or size < 6:
                    self.stream = b''
                elif len(self.stream) >= size:
                    body, self.stream = self.stream[6:size], self.stream[size:]
                    self.control(name, body)
                else:
                    break

    def control(self, number, data):
        session = self.session
        session.log(f'iPod {number:04x} {data[:accessory.LOG_BYTES].hex(" ")}')
        if number == 0xaa00:                    # certificate; any will do
            self.message(0xaa01, param(0, bytes(256)))
        elif number == 0xaa02:                  # sign the challenge
            self.message(0xaa03, param(0, bytes(128)))
        elif number == 0xaa05:
            session.authenticated, session.signature = True, 'iAP2 Accessories'
            session.state = 'identifying'
        elif number == 0x1d00:
            self.message(0x1d01, self.identification())
        elif number == 0x1d02:
            session.state = 'ready'
            self.message(0x6800, param(0, self.COMPONENT) + param(1, b'\x12\x34') +
                         param(2, b'\0\1') + param(4, self.HID))
            self.message(0x5000, param(0, b''.join(param(n) for n in (
                self.TITLE, self.DURATION, self.ALBUM, self.ARTIST))) +
                param(1, b''.join(param(n) for n in (
                    self.STATE, self.POSITION, self.SHUFFLE, self.REPEAT))))
            self.message(0xda00)
        elif number == 0x1d03:
            session.state = 'identification refused'
        elif number == 0x5001:
            for group, value in params(data):
                (self.playback if group else self.item).update(params(value))
                if group and self.POSITION in dict(params(value)):
                    self.position_at = time.monotonic()
        elif number == 0xda01:
            code = dict(params(data)).get(0, b'\7')[0]
            session.device.stream(RATE_CODES[code] if code < len(RATE_CODES) else 44100)

    def identification(self):
        def numbers(values):
            return b''.join(struct.pack('>H', value) for value in values)
        rates = b''.join(param(3, bytes([RATE_CODES.index(rate)])) for rate in RATES)
        return (param(0, text(Car.MODEL)) + param(1, text(Car.MODEL)) +
                param(2, text('ipodvm')) + param(3, text('0001')) + param(4, text('1.0')) +
                param(5, text('1.0')) + param(6, numbers(self.SENDS)) +
                param(7, numbers(self.TAKES)) + param(8, b'\0') + param(9, b'\0\0') +
                param(12, text('en')) + param(13, text('en')) +
                param(15, param(0, b'\0\2') + param(1, text('USB')) + rates) +
                param(18, param(0, self.COMPONENT) + param(1, text('Remote')) + param(2, b'\0')))

    def press(self, request):
        button = request['button']
        if button not in self.BUTTONS:
            raise AccessoryError(f'unknown button {button!r}; use {list(self.BUTTONS)}')
        hold = accessory.seconds(request, 'hold', 0)

        def report(usage):
            self.message(0x6802, param(0, self.COMPONENT) + param(1, usage.to_bytes(2, 'little')))
        report(self.BUTTONS[button])
        try:
            if hold:
                self.session.pause(hold)
        finally:
            here = self.session.phone is self and self.session.state == 'ready'
            if here:
                report(0)
        if not here:
            raise AccessoryError('the iPod left the bus')
        return {}

    def now_playing(self, _):
        def number(values, key):
            return int.from_bytes(values.get(key, b''), 'big')

        def words(key):
            return accessory.c_string(self.item.get(key, b''))
        states = {0: 'stopped', 1: 'playing', 2: 'paused'}
        state = states.get(number(self.playback, self.STATE), 'seeking')
        position = number(self.playback, self.POSITION)
        if state == 'playing':
            position += round((time.monotonic() - self.position_at) * 1000)
        return {'now_playing': {
            'state': state, 'title': words(self.TITLE), 'artist': words(self.ARTIST),
            'album': words(self.ALBUM), 'position_ms': position,
            'length_ms': number(self.item, self.DURATION),
            'shuffle': 'songs' if number(self.playback, self.SHUFFLE) else 'off',
            'repeat': {1: 'one', 2: 'all'}.get(number(self.playback, self.REPEAT), 'off')}}


# ---- the car ----------------------------------------------------------------

class Car(Dock):
    """A display dock on USB that also plays the iPod's digital audio."""

    kind = 'car'
    MODEL = 'ipodvm Car'
    key = 0x110                 # lingoes 0-5 and 10

    def __init__(self, session, **_):
        super().__init__(session, 'display')
        self.model = self.MODEL
        self.lingoes = (GENERAL, SIMPLE_REMOTE, DISPLAY_REMOTE, EXTENDED, DIGITAL_AUDIO)

    def identifying(self):
        super().identifying()
        self.stream(None)

    def stream(self, rate):
        self.session.stream(rate)

    def handle(self, lingo, command, data):
        if lingo != DIGITAL_AUDIO:
            super().handle(lingo, command, data)
        elif command == 0x02:           # which sample rates?
            self.session.send(lingo, 0x03, b''.join(rate.to_bytes(4, 'big') for rate in RATES))
        elif command == 0x04 and len(data) >= 4:        # a song with this rate starts
            self.session.send(lingo, 0x00, [accessory.ACK_OK, command])
            self.stream(accessory.u32(data, 0))

    def status(self):
        return {'attached': self.attached}

    def request(self, request):
        phone = self.session.phone
        if request['cmd'] in ('eject', 'read', 'write', 'mount', 'play', 'silence'):
            raise AccessoryError('a car is in the USB port, not a computer')
        if not phone:
            return super().request(request)
        if self.session.state != 'ready':
            raise AccessoryError(f'the iPod has not accepted the car: {self.session.state}')
        action = {'press': phone.press, 'now-playing': phone.now_playing}.get(request['cmd'])
        if not action:
            raise AccessoryError(f'{request["cmd"]} needs a car with iAP1')
        return action(request)


class CarSession(Session):
    """The car's daemon. Session's General lingo and client socket, on USB."""

    SOCKET, PID_FILE, LOG = 'usbhost.sock', 'usbhost.pid', 'usbhost.log'

    def __init__(self, run, kind, options):
        options = dict(options)
        self.protocol = options.pop('protocol', None)       # None: iAP2, else iAP1
        self.phone = None               # the iAP2 link once the iPod speaks it
        self.detecting = 0
        self.wanted_rate = None
        self.used = None
        self.usb_error = None           # host_loop keeps `error` for QMP
        super().__init__(run, kind, options)

    def open(self):
        self.line = Cable(self.run)
        self.recorder = Recorder(self.run, self.line.link)

    def loops(self):
        return self.host_loop, self.control_loop, self.report_loop, self.audio_loop

    def plug_in(self):
        self.line.link.request('A')
        self.line.jobs.put(self.connect)

    def watch_line(self):
        """The control thread watches the bus instead."""

    # -- threads

    def connect(self):
        """Control thread: enumerate, then start the protocol."""
        self.line.wait_connected(self.stop)
        self.line.enumerate()
        self.usb_error = None
        self.log(f'configured, output reports {self.line.reports}')
        if self.stop.wait(SETTLE):
            return
        with self.lock:
            self.timers = []
            self.parser = accessory.Parser()
            self.authenticated, self.phone, self.detecting = False, None, 0
            self.device.identifying()
            if self.protocol == 'iap1' or self.used == 'iap1':
                self.used = 'iap1'
                self.identify()
            else:
                self.state = 'looking for iAP2'
                self.detect()

    def detect(self):
        if self.detecting == DETECT_TRIES:
            if self.protocol == 'iap2':
                self.state = 'refused: the iPod does not speak iAP2'
                return
            self.log('no iAP2, going on with iAP1')
            self.used = 'iap1'
            self.identify()
            return
        self.detecting += 1
        self.line.send(DETECT)
        self.later(DETECT_TIME, self.detect, 'detect')

    def control_loop(self):
        """Everything on endpoint 0, and the iPod leaving and coming back."""
        while not self.stop.is_set():
            try:
                job = self.line.jobs.get(timeout=0.2)
            except queue.Empty:
                job = None
            try:
                if job:
                    job()
                    if self.line.ready:
                        self.usb_error = None
                elif self.line.ready and not self.line.link.query()['connected']:
                    self.lost()
            except Exception as error:      # a short descriptor, too: try again
                self.log(f'USB: {type(error).__name__}: {error}')
                if self.stop.is_set() or self.line_gone():
                    break
                self.usb_error = str(error)
                try:
                    if not self.line.link.query()['connected']:
                        self.lost()
                    elif not self.line.ready:
                        self.stop.wait(RETRY_TIME)
                        self.line.jobs.put(self.connect)
                except (USBError, OSError):
                    self.stop.set()

    def line_gone(self):
        try:
            self.line.link.query()
            return False
        except (USBError, OSError):
            self.stop.set()
            return True

    def lost(self):
        """The iPod restarted its USB connection."""
        self.log('the iPod left the bus')
        self.line.ready = False
        with self.lock:
            self.authenticated, self.state = False, 'waiting for the iPod'
            self.wanted_rate = None
            self.timers = []
        while not self.line.jobs.empty():
            self.line.jobs.get()
        self.line.jobs.put(self.connect)

    def report_loop(self):
        while not self.stop.is_set():
            try:
                message = self.line.read() if self.line.ready else None
            except (USBError, OSError):
                self.stop.set()
                return
            with self.lock:
                if message:
                    self.received(message)
                self.run_timers()
            if not message:
                time.sleep(0.002)

    def received(self, message):
        if message.startswith(b'\x55'):         # iAP1 leaves out the FF
            message = b'\xff' + message
        if message.startswith(DETECT):
            if self.detecting and not self.phone:
                self.log('the iPod speaks iAP2')
                self.cancel('detect')
                self.used, self.phone = 'iap2', Phone(self)
                self.phone.start()
        elif message.startswith(b'\xff\x5a'):
            if self.phone:
                self.phone.packet(message)
        else:
            self.take(message)

    def stream(self, rate):
        """Ask for digital audio at `rate`, or stop it."""
        if rate == self.wanted_rate:
            return
        self.wanted_rate = rate
        if self.line and self.line.ready:
            self.line.jobs.put(lambda: self.start_stream(rate))

    def start_stream(self, rate):
        """Control thread. After an error the next request for `rate` counts again."""
        try:
            self.line.stream(rate)
        except USBError:
            if self.wanted_rate == rate:
                self.wanted_rate = None
            raise

    def audio_loop(self):
        try:
            while not self.stop.is_set():
                rate = self.wanted_rate if self.line.ready else None
                self.recorder.start(rate)
                if rate:
                    self.recorder.run_for(0.25)
                else:
                    time.sleep(0.05)
        except (USBError, OSError) as error:
            self.log(f'audio: {error}')
        finally:
            self.recorder.stop()

    def handle(self, request):
        reply = super().handle(request)
        if not reply:                           # unplug
            return {'state': 'detached'}
        return {**reply, **({'error': self.usb_error} if self.usb_error else {}),
                'protocol': self.used, 'audio': self.recorder.status()}

    def unplug(self):
        if not self.line_gone():
            self.line.link.request('D')
        self.undo(lambda: core.iap_accept(self.run, False))
        self.line.close()


KINDS['car'] = Car


if __name__ == '__main__':
    if len(sys.argv) != 4 or sys.argv[1] != 'serve':
        sys.exit('usage: headunit.py serve RUN_DIRECTORY OPTIONS_JSON')
    try:
        CarSession(sys.argv[2], 'car', json.loads(sys.argv[3])).serve()
    except (AccessoryError, USBError, core.Failure, OSError) as error:
        (Path(sys.argv[2]) / CarSession.PID_FILE).unlink(missing_ok=True)
        sys.exit(f'car: {error}')
