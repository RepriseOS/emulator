# SPDX-License-Identifier: GPL-2.0-or-later
"""USB host for the emulated iPod: the computer end of the cable.

The machine's OTG model (hw/arm/ipod_classic/ipod_classic_usb_otg.c) speaks a
small request/reply protocol over the run's usb.sock. This module drives it
the way macOS does when an iPod is plugged in: bus reset, enumeration, then
USB mass storage (bulk-only transport) with the SCSI commands a mount and an
eject send.

A plugged-in cable outlives any one CLI call, so a small daemon holds the
link (`python3 usbhost.py serve <run>`). It listens on the run's usbhost.sock
for one JSON request per line and answers with one JSON line; core.py starts
it on `usb plug` and stops it on `usb unplug`.

`usb play` sends sound to an iPod that shows up as a USB Audio 2.0 device, which
RepriseOS's USB Audio In extension does.
"""

import base64
import json
import math
import os
from pathlib import Path
import socket
import struct
import sys
import threading
import time
import wave

OK, NAK, STALL, NODEV = range(4)

# Bulk-only transport (USB Mass Storage Class BOT 1.0).
CBW_SIGNATURE, CSW_SIGNATURE = 0x43425355, 0x53425355
# The iPod's arbiter takes up to 80 x 100 ms to hand over the volume
# (SCSI_AcquireMedium), answering NOT READY meanwhile.
MOUNT_TIMEOUT = 20.0
POLL_INTERVAL = 2.0     # macOS polls removable media with TEST UNIT READY


class USBError(Exception):
    pass


class Stall(USBError):
    pass


class SCSIError(USBError):
    def __init__(self, op, sense):
        self.op, self.sense = op, sense
        key, asc, ascq = sense
        super().__init__(f'SCSI {op:#04x} failed: sense {key:#x}/{asc:#04x}/{ascq:#04x}')


class Link:
    """One connection to the OTG model's host link. Threads share it one
    request at a time."""

    def __init__(self, path, timeout=10.0):
        self.lock = threading.Lock()
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(str(path))

    def close(self):
        self.sock.close()

    def _recv(self, n):
        data = b''
        while len(data) < n:
            chunk = self.sock.recv(n - len(data))
            if not chunk:
                raise USBError('host link closed')
            data += chunk
        return data

    def request(self, op, ep=0, data=b'', length=None):
        if length is None:
            length = len(data)
        with self.lock:
            self.sock.sendall(struct.pack('<BBH', ord(op), ep, length) + data)
            status, _, n = struct.unpack('<BBH', self._recv(4))
            return status, self._recv(n) if n else b''

    def query(self):
        _, reply = self.request('Q')
        return {'vbus': bool(reply[0] & 1), 'attached': bool(reply[0] & 2),
                'connected': bool(reply[0] & 4), 'reset_pending': bool(reply[0] & 8),
                'ep0_idle': bool(reply[0] & 16), 'address': reply[1]}

    def wait(self, flag, value, timeout=2.0):
        """Wait for the firmware to catch up (see the model's 'Q' notes)."""
        deadline = time.monotonic() + timeout
        while self.query()[flag] != value and time.monotonic() < deadline:
            time.sleep(0.001)

    def reset(self):
        """Bus reset, then the 10 ms reset recovery once the firmware took it."""
        status, _ = self.request('R')
        self.wait('reset_pending', False)
        time.sleep(0.01)
        return status


class Host:
    """Control and bulk transfers with NAK retries, like a host controller."""

    def __init__(self, link, timeout=10.0):
        self.link = link
        self.timeout = timeout

    def _retry(self, op, ep, data=b'', length=None, timeout=None):
        deadline = time.monotonic() + (timeout or self.timeout)
        delay = 0.0005
        while True:
            status, reply = self.link.request(op, ep, data, length)
            if status == OK:
                return reply
            if status == STALL:
                raise Stall(f'{op} ep{ep:#x} stalled')
            if status == NODEV:
                raise USBError('the device left the bus')
            if time.monotonic() > deadline:
                raise USBError(f'{op} ep{ep:#x} timed out (NAK)')
            time.sleep(delay)
            delay = min(delay * 2, 0.02)

    def bulk_in(self, ep, length, mps=512, timeout=None):
        """Read up to `length` bytes, stopping at a short packet."""
        data = b''
        while len(data) < length:
            ask = min(length - len(data), 4096)
            ask = max(mps, ask - ask % mps)
            chunk = self._retry('I', ep, length=ask, timeout=timeout)
            data += chunk
            # The reply ends where the device's armed transfer ended; only a
            # packet shorter than the maximum ends the host's transfer.
            if not chunk or len(chunk) % mps:
                break
        return data

    def bulk_out(self, ep, data, mps=512, timeout=None):
        sent = 0
        while True:
            piece = data[sent:sent + 4096 - 4096 % mps]
            taken = struct.unpack('<H', self._retry('O', ep, piece, timeout=timeout))[0]
            sent += taken
            if sent >= len(data):
                return

    def control(self, request_type, request, value=0, index=0, data=b'', length=0):
        setup = struct.pack('<BBHHH', request_type, request, value, index,
                            length if request_type & 0x80 else len(data))
        try:
            return self._control(setup, request_type, data, length)
        except Stall as error:
            raise Stall(f'SETUP {setup.hex()}: {error}') from None

    def _control(self, setup, request_type, data, length):
        self.link.wait('ep0_idle', True)
        status, _ = self.link.request('S', 0, setup)
        if status == NODEV:
            raise USBError('the device left the bus')
        if request_type & 0x80:
            reply = b''
            while len(reply) < length:
                chunk = self._retry('I', 0, length=64)
                reply += chunk
                if len(chunk) < 64:
                    break
            self._retry('O', 0, b'')        # status stage
            return reply
        for i in range(0, len(data), 64):
            self._retry('O', 0, data[i:i + 64])
        self._retry('I', 0, length=64)      # status stage
        return b''


def parse_config(config):
    """The first bulk-only mass storage interface and its bulk endpoints."""
    found, inside, i = None, False, 0
    while i + 2 <= len(config) and config[i]:
        length, kind = config[i], config[i + 1]
        if kind == 4:
            inside = found is None and (config[i + 5], config[i + 7]) == (8, 0x50)
            if inside:
                found = {'interface': config[i + 2]}
        elif kind == 5 and inside and config[i + 3] & 3 == 2:
            address = config[i + 2]
            found['in' if address & 0x80 else 'out'] = address
            found['mps'] = config[i + 4] | config[i + 5] << 8
        i += length
    if not found or 'in' not in found or 'out' not in found:
        raise USBError('no bulk-only mass storage interface')
    return found


class Device:
    """The plugged-in iPod: enumeration and SCSI over bulk-only transport."""

    def __init__(self, link, log):
        self.link = link
        self.host = Host(link)
        self.log = log
        self.tag = 0
        self.info = {}
        self.msc = None
        self.block_size = None
        self.blocks = None

    def wait_connected(self, timeout=10.0):
        deadline = time.monotonic() + timeout
        while not self.link.query()['connected']:
            if time.monotonic() > deadline:
                raise USBError('the iPod kept D+ low: no USB connection')
            time.sleep(0.05)

    def enumerate(self):
        """Reset and enumerate like macOS: descriptors, address, configuration."""
        control = self.host.control
        self.link.reset()
        device = control(0x80, 6, 0x100, 0, length=64)
        self.link.reset()
        control(0x00, 5, 1)                                 # SET_ADDRESS 1
        time.sleep(0.002)                                   # set-address recovery
        device = control(0x80, 6, 0x100, 0, length=18)
        head = control(0x80, 6, 0x200, 0, length=9)
        config = control(0x80, 6, 0x200, 0, length=head[2] | head[3] << 8)
        strings = {}
        for name, index in (('manufacturer', device[14]), ('product', device[15]),
                            ('serial', device[16])):
            if index:
                try:
                    strings[name] = control(0x80, 6, 0x300 | index, 0x409,
                                            length=255)[2:].decode('utf-16le')
                except Stall:
                    pass
        msc = parse_config(config)
        control(0x00, 9, config[5])                         # SET_CONFIGURATION
        try:
            max_lun = control(0xa1, 0xfe, 0, msc['interface'], length=1)[0]
        except Stall:
            max_lun = 0
        vendor, product = struct.unpack_from('<HH', device, 8)
        self.msc = msc
        self.info = dict(strings, vendor=f'{vendor:04x}', product_id=f'{product:04x}',
                         interface=msc['interface'], bulk_in=f'{msc["in"]:#04x}',
                         bulk_out=f'{msc["out"]:#04x}', max_lun=max_lun)
        self.log(f'enumerated {self.info}')
        return self.info

    def configure(self):
        """Reset and select the only configuration, whatever it holds."""
        control = self.host.control
        self.link.reset()
        control(0x80, 6, 0x100, 0, length=64)
        self.link.reset()
        control(0x00, 5, 1)
        time.sleep(0.002)
        head = control(0x80, 6, 0x200, 0, length=9)
        config = control(0x80, 6, 0x200, 0, length=head[2] | head[3] << 8)
        control(0x00, 9, config[5])
        return config

    def scsi(self, cdb, data_in=0, data_out=b'', timeout=30.0):
        """One BOT command. Returns (status, data); status 0 is good."""
        self.tag = (self.tag + 1) & 0xffffffff
        length = data_in or len(data_out)
        flags = 0x80 if data_in else 0
        cbw = struct.pack('<IIIBBB', CBW_SIGNATURE, self.tag, length, flags, 0,
                          len(cdb)) + cdb.ljust(16, b'\0')
        host, msc = self.host, self.msc
        host.bulk_out(msc['out'], cbw, msc['mps'], timeout)
        data = b''
        try:
            if data_in:
                data = host.bulk_in(msc['in'], data_in, msc['mps'], timeout)
            elif data_out:
                host.bulk_out(msc['out'], data_out, msc['mps'], timeout)
        except Stall:
            # A real host clears the halt (CLEAR_FEATURE) and reads the CSW.
            ep = msc['in'] if data_in else msc['out']
            host.control(0x02, 1, 0, ep)
        csw = host.bulk_in(msc['in'], 13, msc['mps'], timeout)
        if len(csw) != 13 or struct.unpack_from('<II', csw) != (CSW_SIGNATURE, self.tag):
            self.reset_recovery()
            raise USBError(f'bad CSW ({len(csw)} bytes: {csw[:16].hex()})')
        return csw[12], data

    def reset_recovery(self):
        """BOT reset recovery: Bulk-Only Mass Storage Reset, then clear both halts."""
        control, msc = self.host.control, self.msc
        self.log('reset recovery')
        control(0x21, 0xff, 0, msc['interface'])
        control(0x02, 1, 0, msc['in'])
        control(0x02, 1, 0, msc['out'])

    def command(self, cdb, data_in=0, data_out=b'', timeout=30.0):
        status, data = self.scsi(cdb, data_in, data_out, timeout)
        if status:
            raise SCSIError(cdb[0], self.request_sense())
        return data

    def request_sense(self):
        _, sense = self.scsi(bytes([0x03, 0, 0, 0, 18, 0]), 18)
        return (sense[2] & 0xf, sense[12], sense[13]) if len(sense) >= 14 else (0, 0, 0)

    def test_unit_ready(self):
        """None when ready, else the sense (key, ASC, ASCQ)."""
        status, _ = self.scsi(bytes(6))
        return None if status == 0 else self.request_sense()

    def mount(self):
        """What a Mac sends when the volume shows up, up to reading the boot sector."""
        inquiry = self.command(bytes([0x12, 0, 0, 0, 36, 0]), 36)
        self.info['inquiry'] = {'vendor': inquiry[8:16].decode(errors='replace').strip(),
                                'product': inquiry[16:32].decode(errors='replace').strip(),
                                'revision': inquiry[32:36].decode(errors='replace').strip(),
                                'removable': bool(inquiry[1] & 0x80)}
        deadline = time.monotonic() + MOUNT_TIMEOUT
        polls = 0
        while (sense := self.test_unit_ready()) is not None:
            if time.monotonic() > deadline:
                raise SCSIError(0, sense)
            polls += 1
            time.sleep(0.2)
        last, self.block_size = struct.unpack('>II', self.command(bytes([0x25] + [0] * 9), 8))
        self.blocks = last + 1
        self.command(bytes([0x1e, 0, 0, 0, 1, 0]))          # PREVENT MEDIUM REMOVAL
        boot = self.read(0, 1)                              # the FAT boot sector
        self.info.update(block_size=self.block_size, blocks=self.blocks,
                         not_ready_polls=polls, boot_signature=boot[510:512].hex())
        self.log(f'mounted {self.info}')
        return self.info

    def _check(self, lba, count):
        if not self.block_size:
            raise USBError('the volume is not mounted (usb plug without --no-mount)')
        if lba < 0 or count < 1 or count > 0xffff or lba + count > self.blocks:
            raise USBError(f'blocks {lba}..{lba + count - 1} are outside 0..{self.blocks - 1}')

    def read(self, lba, count):
        self._check(lba, count)
        cdb = struct.pack('>BBIBHB', 0x28, 0, lba, 0, count, 0)
        return self.command(cdb, count * self.block_size)

    def write(self, lba, data):
        if not self.block_size:
            self._check(lba, 1)
        if not data or len(data) % self.block_size:
            raise USBError(f'write length must be a multiple of {self.block_size}')
        self._check(lba, len(data) // self.block_size)
        cdb = struct.pack('>BBIBHB', 0x2a, 0, lba, 0, len(data) // self.block_size, 0)
        self.command(cdb, data_out=data)

    def eject(self):
        """Sync, allow removal, then START STOP UNIT with LoEj: a Finder eject."""
        self.command(bytes([0x35] + [0] * 9))               # SYNCHRONIZE CACHE
        self.command(bytes([0x1e, 0, 0, 0, 0, 0]))          # ALLOW MEDIUM REMOVAL
        self.command(bytes([0x1b, 0, 0, 0, 0x02, 0]))       # STOP, eject


# ---- USB Audio 2.0 ----------------------------------------------------------

AUDIO_RATES = (44100, 48000)
AUDIO_WAIT = 25.0           # s for the iPod to come back as an audio device
AUDIO_LAG = 0.1             # s the player may fall behind and still catch up


def parse_audio(config):
    """The entities and the endpoint of a USB Audio 2.0 device, or None."""
    found, interface, at = {}, None, 0
    while at + 2 <= len(config) and config[at]:
        length, kind = config[at], config[at + 1]
        if kind == 4:
            interface = config[at:at + length]
            if interface[5:7] == b'\1\1':
                found['control'] = interface[2]
        elif kind == 0x24 and interface and interface[5:7] == b'\1\1':
            if config[at + 2] == 0x0a:              # clock source
                found['clock'] = config[at + 3]
        elif kind == 5 and interface and interface[5:7] == b'\1\2':
            if config[at + 3] & 3 == 1 and not config[at + 2] & 0x80:
                found.update(interface=interface[2], alternate=interface[3],
                             endpoint=config[at + 2])
        elif kind == 5 and interface and interface[5] == 3 and config[at + 2] & 0x80:
            found['keys'] = config[at + 2]
        at += length
    return found if {'control', 'clock', 'interface'} <= set(found) else None


def tone_frames(hertz, rate):
    """Endless 16-bit stereo sine, in pieces of any size."""
    at = 0
    count = yield
    while True:
        samples = (round(8000 * math.sin(2 * math.pi * hertz * (at + i) / rate))
                   for i in range(count))
        data = b''.join(struct.pack('<hh', sample, sample) for sample in samples)
        at = (at + count) % rate            # whole hertz: the phase repeats every second
        count = yield data


def wav_frames(path):
    """The same from a WAV file; ends with it."""
    with wave.open(str(path), 'rb') as source:
        channels = source.getnchannels()
        count = yield
        while data := source.readframes(count):
            if channels == 1:
                data = b''.join(data[i:i + 2] * 2 for i in range(0, len(data), 2))
            count = yield data


class Player:
    """Sends one packet per millisecond to the iPod's audio endpoint."""

    def __init__(self, link, audio, rate, frames, source):
        self.link, self.audio, self.rate = link, audio, rate
        self.frames, self.source = frames, source
        self.packets, self.late, self.keys = 0, 0, []
        self.error = None
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)

    def run(self):
        try:
            self.play()
        except (USBError, OSError) as error:
            self.error = str(error)
        self.stop.set()

    def play(self):
        next(self.frames)
        due = time.monotonic()
        packet = None
        while not self.stop.is_set():
            if packet is None:
                ms = self.packets
                count = (ms + 1) * self.rate // 1000 - ms * self.rate // 1000
                try:
                    packet = self.frames.send(count)
                except StopIteration:
                    return
            wait = due - time.monotonic()
            if wait > 0:
                time.sleep(wait)
            elif wait < -AUDIO_LAG:
                self.late += 1
                due = time.monotonic()
            status, _ = self.link.request('O', self.audio['endpoint'], packet)
            if status == NODEV:
                raise USBError('the device left the bus')
            if status != OK:
                time.sleep(0.0003)      # not armed yet: the same packet again
                continue
            packet, due = None, due + 0.001
            self.packets += 1
            if self.packets % 20 == 0 and 'keys' in self.audio:
                status, report = self.link.request('I', self.audio['keys'], length=64)
                if status == OK and any(report):
                    self.keys = (self.keys + [report.hex()])[-20:]

    def status(self):
        return {'source': self.source, 'rate': self.rate, 'playing': not self.stop.is_set(),
                'packets': self.packets, 'late': self.late, 'keys': self.keys,
                **({'error': self.error} if self.error else {})}


# ---- daemon -----------------------------------------------------------------

class Daemon:
    def __init__(self, run):
        self.run = Path(run)
        self.lock = threading.Lock()
        self.logfile = (self.run / 'usbhost.log').open('a', buffering=1)
        self.link = Link(self.run / 'usb.sock')
        self.device = Device(self.link, self.log)
        self.state = 'detached'
        self.mounted = False
        self.error = None
        self.player = None
        self.streaming = False          # the audio interface's alternate setting is on
        self.stop = threading.Event()
        try:
            self.qemu_pid = int((self.run / 'pid').read_text())
        except (FileNotFoundError, ValueError):
            self.qemu_pid = None

    def qemu_alive(self):
        if self.qemu_pid is None:
            return True
        try:
            os.kill(self.qemu_pid, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            pass
        return True

    def log(self, message):
        self.logfile.write(f'{time.strftime("%H:%M:%S")} {message}\n')

    def status(self):
        return dict(self.link.query(), state=self.state, mounted=self.mounted,
                    error=self.error, device=self.device.info,
                    **({'audio': self.player.status()} if self.player else {}))

    def handle(self, request):
        cmd = request.get('cmd')
        dev = self.device
        if cmd in ('mount', 'read', 'write', 'eject') and not dev.msc:
            raise USBError('the iPod is not connected as a disk')
        if cmd == 'status':
            return self.status()
        if cmd == 'plug':
            self.link.request('A')
            self.state, self.error = 'attached', None
            dev.wait_connected()
            dev.enumerate()
            self.state = 'configured'
            if request.get('mount', True):
                dev.mount()
                self.mounted, self.state = True, 'mounted'
            return self.status()
        if cmd == 'mount':
            dev.mount()
            self.mounted, self.state = True, 'mounted'
            return self.status()
        if cmd == 'read':
            data = dev.read(int(request['lba']), int(request.get('count', 1)))
            return {'data': base64.b64encode(data).decode()}
        if cmd == 'write':
            data = base64.b64decode(request['data'])
            dev.write(int(request['lba']), data)
            return {'written': len(data)}
        if cmd == 'eject':
            dev.eject()
            self.mounted, self.state = False, 'ejected'
            return self.status()
        if cmd == 'play':
            self.play(request)
            return self.status()
        if cmd == 'silence':
            self.silence()
            return self.status()
        if cmd == 'unplug':
            self.silence()
            self.link.request('D')
            self.state, self.mounted = 'detached', False
            self.stop.set()
            return self.status()
        raise USBError(f'unknown command {cmd!r}')

    def play(self, request):
        rate, path = request.get('rate'), request.get('wav')
        if path:
            with wave.open(path, 'rb') as source:
                if source.getsampwidth() != 2 or source.getnchannels() > 2:
                    raise USBError('the WAV must have 16-bit samples and one or two channels')
                if rate and rate != source.getframerate():
                    raise USBError(f'the WAV has {source.getframerate()} Hz, not {rate}')
                rate = source.getframerate()
        rate = rate or 48000
        if rate not in AUDIO_RATES:
            raise USBError(f'the rate must be one of {list(AUDIO_RATES)}, not {rate}')
        tone = int(request.get('tone') or 1000)
        self.silence()
        audio = self.audio = self.audio_device()
        control = self.device.host.control
        control(0x21, 1, 0x0100, audio['clock'] << 8 | audio['control'],
                data=struct.pack('<I', rate))
        control(0x01, 11, audio['alternate'], audio['interface'])
        self.streaming = True
        frames = wav_frames(path) if path else tone_frames(tone, rate)
        self.state = 'audio'
        self.player = Player(self.link, audio, rate, frames, path or f'{tone} Hz')
        self.player.thread.start()

    def silence(self):
        if self.player:
            self.player.stop.set()
            self.player.thread.join()
        if self.streaming:
            self.streaming = False
            try:
                self.device.host.control(0x01, 11, 0, self.audio['interface'])
            except (USBError, OSError) as error:
                self.log(f'silence: {error}')

    def no_disk(self):
        """The iPod is no disk any more, or not yet."""
        self.device.msc = self.device.block_size = self.device.blocks = None
        self.mounted = False

    def audio_device(self):
        """The iPod as an audio device. It comes up as a disk first and starts
        its USB connection again."""
        device, deadline = self.device, time.monotonic() + AUDIO_WAIT
        while True:
            try:
                device.wait_connected(timeout=1.0)
                audio = parse_audio(device.configure())
                if audio:
                    self.no_disk()
                    device.info = {'interface': audio['interface'],
                                   'audio_out': f'{audio["endpoint"]:#04x}'}
                    return audio
                if not device.msc:
                    device.enumerate()
                while time.monotonic() < deadline:
                    device.test_unit_ready()
                    time.sleep(0.2)
            except USBError as error:
                self.log(f'waiting for USB audio: {error}')
                self.no_disk()
                self.state = 'attached'
            if time.monotonic() > deadline:
                raise USBError('the iPod is no audio device; install USB Audio In and set '
                               'Settings > Computer to USB Audio')
            time.sleep(0.1)

    def poll(self):
        """Poll the medium while mounted, as macOS does. End the stream after a WAV."""
        while not self.stop.wait(POLL_INTERVAL):
            with self.lock:
                if self.streaming and self.player and self.player.stop.is_set():
                    self.silence()
                if not self.mounted or self.stop.is_set():
                    continue
                try:
                    sense = self.device.test_unit_ready()
                    if sense is not None:
                        self.log(f'TEST UNIT READY: sense {sense}')
                except USBError as error:
                    self.error = str(error)
                    self.mounted, self.state = False, 'lost'
                    self.log(f'poll: {error}')

    def serve(self):
        path = self.run / 'usbhost.sock'
        path.unlink(missing_ok=True)
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(str(path))
        server.listen(4)
        server.settimeout(0.5)
        (self.run / 'usbhost.pid').write_text(str(os.getpid()))
        threading.Thread(target=self.poll, daemon=True).start()
        self.log('serving')
        try:
            while not self.stop.is_set():
                if not self.qemu_alive():
                    self.log('QEMU exited')
                    break
                try:
                    conn, _ = server.accept()
                except socket.timeout:
                    continue
                try:
                    with conn, conn.makefile('rwb', buffering=0) as stream:
                        line = stream.readline()
                        try:
                            request = json.loads(line)
                            with self.lock:
                                reply = {'ok': True, **self.handle(request)}
                        except Exception as error:      # keep the cable in
                            self.log(f'{line.strip()!r}: {type(error).__name__}: {error}')
                            reply = {'ok': False, 'error': str(error) or type(error).__name__}
                        stream.write(json.dumps(reply).encode() + b'\n')
                except OSError as error:
                    self.log(f'client went away: {error}')
        finally:
            self.log('stopped')
            path.unlink(missing_ok=True)
            (self.run / 'usbhost.pid').unlink(missing_ok=True)
            self.link.close()


def call(run, request, timeout=120.0):
    """Send one request to the run's daemon and return its reply."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    sock.connect(str(Path(run) / 'usbhost.sock'))
    with sock, sock.makefile('rwb', buffering=0) as stream:
        stream.write(json.dumps(request).encode() + b'\n')
        line = stream.readline()
    if not line:
        raise USBError('the USB host closed the connection; see usbhost.log')
    reply = json.loads(line)
    if not reply.pop('ok'):
        raise USBError(reply['error'])
    return reply


if __name__ == '__main__':
    if len(sys.argv) != 3 or sys.argv[1] != 'serve':
        sys.exit('usage: usbhost.py serve RUN_DIRECTORY')
    Daemon(sys.argv[2]).serve()
