# SPDX-License-Identifier: GPL-2.0-or-later
"""VM lifecycle, input, screenshots and profiling for iPod classic RepriseOS VMs.

Functions return plain data and report progress through `log` (stderr), so
the CLI and the MCP server can share them. Each VM lives in
/tmp/ipodvm/<name>/, short enough for macOS's 104-byte Unix socket limit.
"""
import bisect
import contextlib
import ctypes
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import time
import zlib

import bootflash

TOOL = Path(__file__).resolve().parent
QEMU_ROOT = TOOL.parent.parent
QEMU = QEMU_ROOT / 'build/qemu-system-arm'
PLUGIN_DIR = QEMU_ROOT / 'build/contrib/plugins'
PLUGIN = PLUGIN_DIR / 'libfuncprof.so'
RUNS = Path('/tmp/ipodvm')

# IMG1 header stripped for QEMU's raw -kernel load at 0x08000000.
IMG1_HEADER = 0x800

# Complete feature-test configuration for firmware 2.0.5 (see
# docs/ipod/options.md): the per-frame engine model as in run7g.sh,
# plus SHA1_ZERO for test disks whose iTunesDB hash is blanked.
ENVIRONMENT = dict(
    SHA1_ZERO='1', SM1_IRQ='1', SM1_SYNC='1', SM1_DECODE='1',
    HLE_AUDIO_DATAPATH='1', AUDIOPACE='1', DISP_ALPHA='1', PMUCHARGER='adapter',
)

WHEEL_KEYS = {'q', 'e'}
# After a key, input waits until the frame has changed and then held for
# SETTLE_HOLDS polls POLL s apart, but at least KEY_FLOOR s (past the 200 ms
# hold) and at most WHEEL_WAIT or BUTTON_WAIT s.
WHEEL_WAIT, BUTTON_WAIT = 3.0, 5.0
POLL, SETTLE_HOLDS, KEY_FLOOR = 0.25, 2, 0.4
# Areas that change on their own (marquee labels, scrolling captions) are found
# by sampling ANIMATION_SAMPLES frames POLL s apart before a verified press and
# are left out of its comparison. Each changed band of rows (gaps up to
# ANIMATION_GAP rows joined) becomes a box padded by ANIMATION_PAD px, since
# moving text soon covers pixels next to where it was sampled.
ANIMATION_SAMPLES, ANIMATION_GAP, ANIMATION_PAD = 6, 2, 4
# A change no taller than SMALL_CHANGE px below the title bar may be a marquee
# that was paused while sampling, so the screen is sampled again before it counts.
SMALL_CHANGE, TITLE_BAR = 60, 21
# Beyond this fraction of the compared area masked, a press cannot be verified.
MAX_ANIMATED = 0.5
KEY_NAMES = {'select': 'ret', 'menu': 'w', 'up': 'q', 'down': 'e',
             'prev': 'a', 'next': 'd', 'play': 's'}
VALID_KEYS = set(KEY_NAMES) | set(KEY_NAMES.values())

# --boot-key: how long the key stays down from power-on. The Rockbox bootloader
# reads the keys once, in its first two seconds.
BOOT_KEY_SECONDS = 3.0
# A bootloader message that stays for this long is an error. Loading the firmware
# from a slow disk keeps one up for a few seconds.
BOOT_MESSAGE_WAIT = 25.0

# The display pipe's control register: a bit for each of its five layers and one
# for the video window (S5L8702_DISP_CONTROL in ipod_classic_disp.h).
DISPLAY_CONTROL, DISPLAY_LAYERS = 0x38900008, 0xfc

# Firmware 2.0.5 standby: after about two minutes idle on battery or USB power
# 0x22002dcc gates the clocks and halts in WFI at 0x22002e70 (QEMU reports the
# PC after it). Any key wakes it.
STANDBY_WFI = range(0x22002e6c, 0x22002e78)

# --power: what the PMU reports as external power (PMUCHARGER at start-up, the
# machine's "power" property while running). The firmware only enters standby
# without the wall adapter; on the adapter it idles on the Charging screen.
POWER = {'adapter': 'adapter', 'usb': 'usb', 'battery': None}

# --drive: the drive the VM reports in IDENTIFY and how fast it answers (the
# disk-profile property of s5l8702.ata, or of s5l8702.sdci for CE-ATA, see
# ipod_classic_disk_timing.c). Without
# it the disk reports no rotation rate and completes at host speed.
DRIVES = {
    'hdd': ['ide-hd.rotation_rate=4200', 'ide-hd.model=TOSHIBA MK1634GAL',
            'driver=s5l8702.ata,property=disk-profile,value=hdd'],
    'flash': ['ide-hd.rotation_rate=1', 'ide-hd.model=iFlash-Platform iPod Adapters',
              'driver=s5l8702.ata,property=disk-profile,value=flash'],
    # A 160 GB drive of the thick 2007 iPod classic, on the CE-ATA bus. The
    # name is what an iPod reports (RepriseOS/repriseos#114). 4200 rpm comes
    # from parts sellers. The mechanical timing is the Toshiba's, assumed to be
    # close.
    'ce-ata': ['ide-hd.rotation_rate=4200', 'ide-hd.model=SAMSUNG HS161JQ',
               'driver=s5l8702.sdci,property=disk-profile,value=hdd'],
}

# --cpu ipod: run guest code as fast as an iPod classic does (QEMU -icount
# mips=N,align=on): N million instructions a second at 216 MHz for code that
# stays in the caches, the machine's "cpu-mips" property while running. The
# rate follows the clock the firmware sets, and the machine's cache model adds
# what misses, branches and the write buffer cost. Without it the CPU runs at
# host speed.
IPOD_MIPS = 209
CPU = ('host', 'ipod')

# battery: the raw battery-sense reading the PMU's A/D converter returns
# (PMUBATT at start-up, the machine's "battery" property while running).
MAX_BATTERY, DEFAULT_BATTERY = 1023, 844

# speed: the machine's "speed" property runs the timer block, and with it the
# firmware's kernel tick and microsecond counter, up to 64x faster.
MAX_SPEED = 64

# The payload's panic screen (payload/panic.c) uses only its background
# (RGB565 0x1803) and white, with "OS PANIC" drawn in the PANIC_TITLE box
# (x0, y0, x1, y1). It is sampled every PANIC_STEP px, PANIC_TOLERANCE per channel.
PANIC_BACKGROUND, PANIC_WHITE = (24, 0, 24), (255, 255, 255)
PANIC_TITLE, PANIC_STEP, PANIC_TOLERANCE = (12, 10, 108, 24), 8, 12


class Failure(Exception):
    pass


class Panic(Failure):
    """The RepriseOS payload crashed and shows its OS PANIC screen."""


def log(message):
    print(message, file=sys.stderr, flush=True)


# ---- QMP ------------------------------------------------------------------

class QMP:
    def __init__(self, run):
        self.run = run
        # One scratch screendump per client, deleted after every read. QEMU can
        # still write one after its client timed out and exited; the next
        # client removes those.
        self.scratch = run / f'.frame-{os.getpid()}.ppm'
        for stale in run.glob('.frame-*.ppm'):
            pid = stale.stem.removeprefix('.frame-')
            if not (pid.isdigit() and pid_alive(int(pid))):
                stale.unlink(missing_ok=True)
        # QEMU serves one client. A second one waits, and more are refused.
        deadline = time.monotonic() + 30
        while True:
            self.socket = socket.socket(socket.AF_UNIX)
            self.socket.settimeout(30)
            try:
                self.socket.connect(str(run / 'qmp.sock'))
                break
            except OSError as error:
                self.socket.close()
                if (not isinstance(error, ConnectionRefusedError) or not vm_pid(run) or
                        time.monotonic() > deadline):
                    raise Failure(f'{run.name}: cannot reach QMP ({error}); is the VM running?')
            time.sleep(0.1)
        try:
            self.stream = self.socket.makefile('rwb', buffering=0)
            if 'QMP' not in json.loads(self.stream.readline()):
                raise Failure('unexpected QMP greeting')
            self.execute('qmp_capabilities')
        except OSError as error:
            self.socket.close()
            raise Failure(f'{run.name}: cannot reach QMP ({error}); is the VM running?')
        except Failure:
            self.socket.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        # The stream holds its own reference to the socket: until it closes too,
        # QEMU keeps this client and does not greet the next one.
        self.stream.close()
        self.socket.close()
        # A timed-out screendump can still be written after the call failed.
        self.scratch.unlink(missing_ok=True)

    def execute(self, name, arguments=None):
        message = {'execute': name}
        if arguments is not None:
            message['arguments'] = arguments
        self.stream.write((json.dumps(message) + '\n').encode())
        while True:
            try:
                line = self.stream.readline()
            except socket.timeout:
                raise Failure(f'{self.run.name}: QMP {name} timed out; '
                              'is QEMU stopped or hung?')
            if not line:
                raise Failure('QMP disconnected')
            reply = json.loads(line)
            if 'error' in reply:
                raise Failure(f"QMP {name}: {reply['error'].get('desc', reply['error'])}")
            if 'return' in reply:
                return reply['return']

    def hmp(self, line):
        return self.execute('human-monitor-command', {'command-line': line})

    def running(self):
        return self.execute('query-status')['running']

    def cont(self):
        self.execute('cont')

    def stop(self):
        self.execute('stop')

    def run_for(self, seconds):
        """Give the guest real run time, then pause it again."""
        self.cont()
        try:
            time.sleep(seconds)
        finally:
            self.stop()

    def frame(self):
        """Return (width, height, rgb bytes) of the current display."""
        try:
            self.execute('screendump', {'filename': str(self.scratch)})
            return read_ppm(self.scratch.read_bytes())
        finally:
            self.scratch.unlink(missing_ok=True)

    def png(self, path, tv=False):
        self.execute('screendump', {'filename': str(path), 'format': 'png',
                                    **({'device': 'tv'} if tv else {})})
        return path

    def shot(self, label):
        return self.png(next_shot(self.run, label))

    def registers(self):
        text = self.hmp('info registers')
        regs = {f'r{int(n)}': int(v, 16)
                for n, v in re.findall(r'\bR(\d\d)=([0-9a-fA-F]{8})', text)}
        regs.update(sp=regs.get('r13', 0), lr=regs.get('r14', 0), pc=regs.get('r15', 0))
        return regs


# ---- GDB stub ------------------------------------------------------------

# QEMU's ARM register numbers: r0-r15, FPA slots 16-24, CPSR 25.
REGISTER_NUMBERS = dict({f'r{i}': i for i in range(16)}, sp=13, lr=14, pc=15, cpsr=25)
CPSR_THUMB = 0x20
POINT_KINDS = {'hw': 1, 'w': 2, 'r': 3, 'a': 4}
STOP_TIMEOUT = 10
KEY_GAP = 1.0      # guest run time between keys sent while waiting for a hit


class StubTimeout(Failure):
    pass


class GDB:
    """One-shot client for QEMU's GDB stub on gdb.sock.

    Connecting pauses the guest. QEMU removes every breakpoint on a `?` query
    and on detach, and detach also resumes the guest, so this client sends
    neither: points last only while one command holds the connection, and
    closing the socket leaves the guest paused.
    """

    def __init__(self, run):
        self.run = run
        self.buffer = b''
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(STOP_TIMEOUT)
        try:
            self.socket.connect(str(run / 'gdb.sock'))
            self.command('qSupported:swbreak+;hwbreak+')
        except OSError as error:
            self.socket.close()
            raise Failure(f'{run.name}: cannot reach the GDB stub ({error}); is the VM running?')
        except Failure:
            self.socket.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.socket.close()

    def byte(self, deadline):
        if not self.buffer:
            self.socket.settimeout(max(0.01, deadline - time.time()))
            try:
                self.buffer = self.socket.recv(4096)
            except socket.timeout:
                raise StubTimeout('GDB stub did not answer') from None
            if not self.buffer:
                raise Failure('GDB stub disconnected')
        byte, self.buffer = self.buffer[:1], self.buffer[1:]
        return byte

    def send(self, payload):
        body = payload.encode('latin-1')
        self.socket.sendall(b'$%s#%02x' % (body, sum(body) & 0xff))
        deadline = time.time() + STOP_TIMEOUT
        while (ack := self.byte(deadline)) != b'+':
            if ack == b'-':
                raise Failure(f'GDB stub rejected {payload[:24]!r}')

    def receive(self, timeout=STOP_TIMEOUT):
        deadline = time.time() + timeout
        while self.byte(deadline) != b'$':
            pass
        data = bytearray()
        while (byte := self.byte(deadline)) != b'#':
            data += byte
        self.byte(deadline), self.byte(deadline)    # checksum; the local stub is trusted
        self.socket.sendall(b'+')
        return rsp_decode(data)

    def command(self, payload):
        self.send(payload)
        reply = self.receive()
        if re.fullmatch(r'E[0-9a-fA-F]{2}', reply):
            raise Failure(f'GDB {payload[:24]}: error {reply}')
        return reply

    def wait_stop(self, timeout):
        """Return the stop reply, or None when the guest is still running at the deadline."""
        try:
            return parse_stop(self.receive(timeout))
        except StubTimeout:
            return None

    def interrupt(self):
        """Stop the guest; a stop that raced the interrupt (or a QMP pause) also counts."""
        self.socket.sendall(b'\x03')
        return self.wait_stop(STOP_TIMEOUT)

    def step(self):
        self.send('s')
        return parse_stop(self.receive())

    def read(self, address, length):
        data = bytearray()
        while len(data) < length:
            count = min(0x400, length - len(data))
            data += bytes.fromhex(self.command(f'm{address + len(data):x},{count:x}'))
        return bytes(data)

    def write(self, address, data):
        for offset in range(0, len(data), 0x400):
            chunk = data[offset:offset + 0x400]
            self.command(f'M{address + offset:x},{len(chunk):x}:{chunk.hex()}')

    def registers(self):
        words = struct.unpack_from('<16I', bytes.fromhex(self.command('g')))
        regs = {f'r{i}': value for i, value in enumerate(words)}
        regs['cpsr'] = self.register(REGISTER_NUMBERS['cpsr'])
        regs.update(sp=regs['r13'], lr=regs['r14'], pc=regs['r15'])
        return regs

    def register(self, number):
        return struct.unpack('<I', bytes.fromhex(self.command(f'p{number:x}')))[0]

    def set_register(self, number, value):
        self.command(f'P{number:x}={struct.pack("<I", value).hex()}')

    def insert(self, point):
        if self.command('Z%d,%x,%x' % point) != 'OK':
            raise Failure(f'GDB stub does not support {format_point(point)}')

    def remove(self, point):
        self.command('z%d,%x,%x' % point)

    def call(self, address, *arguments):
        """Call the guest function at `address` (odd = Thumb) on the stopped
        task with up to four arguments and return its r0.

        The call returns to the current pc, where r0-r3, r12, lr and the flags
        are put back, so the stop must be a place where the task may run the
        function and no other breakpoint may hit meanwhile.
        """
        regs = self.registers()
        thumb = regs['cpsr'] & CPSR_THUMB
        back = (0, regs['pc'], 2 if thumb else 4)
        for number, value in enumerate(arguments):
            self.set_register(number, value)
        self.set_register(REGISTER_NUMBERS['lr'], regs['pc'] | (1 if thumb else 0))
        self.set_register(REGISTER_NUMBERS['cpsr'],
                          regs['cpsr'] & ~CPSR_THUMB | (CPSR_THUMB if address & 1 else 0))
        self.set_register(REGISTER_NUMBERS['pc'], address & ~1)
        self.insert(back)
        try:
            self.send('c')
            if self.wait_stop(STOP_TIMEOUT) is None:
                self.interrupt()
                raise Failure(f'guest call {address:#010x} did not return')
        finally:
            self.remove(back)
        after = self.registers()
        if (after['pc'], after['sp']) != (regs['pc'], regs['sp']):
            raise Failure(f'guest call {address:#010x} stopped at {after["pc"]:#010x}')
        for name in ('r0', 'r1', 'r2', 'r3', 'r12', 'lr', 'cpsr'):
            self.set_register(REGISTER_NUMBERS[name], regs[name])
        return after['r0']


def rsp_decode(data):
    """Undo RSP escapes (`}`) and run-length encoding (`*`)."""
    out = bytearray()
    i = 0
    while i < len(data):
        if data[i] == 0x7d:
            i += 1
            out.append(data[i] ^ 0x20)
        elif data[i] == 0x2a:
            i += 1
            out += out[-1:] * (data[i] - 29)
        else:
            out.append(data[i])
        i += 1
    return out.decode('latin-1')


def parse_stop(reply):
    stop = {'signal': int(reply[1:3], 16) if reply[:1] in ('T', 'S') else None}
    for field in reply[3:].split(';'):
        key, _, value = field.partition(':')
        if key in ('watch', 'rwatch', 'awatch'):
            stop['watch'] = int(value, 16)
    return stop


def read_ppm(data):
    fields, offset = [], 0
    while len(fields) < 4:
        while data[offset:offset + 1].isspace():
            offset += 1
        if data[offset:offset + 1] == b'#':
            offset = data.index(b'\n', offset) + 1
            continue
        end = offset
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[offset:end])
        offset = end
    if fields[0] != b'P6' or fields[3] != b'255':
        raise Failure('unsupported screendump format')
    width, height = int(fields[1]), int(fields[2])
    return width, height, data[offset + 1:offset + 1 + width * height * 3]


def compared_area(frame, region):
    """(x0, y0, x1, y1) of `region` (X, Y, W, H) clipped to the frame, or all of it."""
    width, height, _ = frame
    if region is None:
        return 0, 0, width, height
    x, y, w, h = region
    return max(x, 0), max(y, 0), min(x + w, width), min(y + h, height)


def row_spans(y, left, right, mask):
    """Parts of row `y` between `left` and `right` outside the mask boxes."""
    spans = [(left, right)]
    for x0, y0, x1, y1 in mask:
        if y0 <= y < y1:
            spans = [s for lo, hi in spans
                     for s in ((lo, min(hi, x0)), (max(lo, x1), hi)) if s[0] < s[1]]
    return spans


def digest(frame, region=None, mask=()):
    """Hash the frame, or its `region`, leaving out the `mask` boxes."""
    width, height, rgb = frame
    if region is None and not mask:
        return hashlib.sha1(rgb).hexdigest()
    left, top, right, bottom = compared_area(frame, region)
    parts = (rgb[(y * width + lo) * 3:(y * width + hi) * 3]
             for y in range(top, bottom) for lo, hi in row_spans(y, left, right, mask))
    return hashlib.sha1(b''.join(parts)).hexdigest()


def changed_rows(a, b, region=None, mask=()):
    """{y: (x0, x1)} spans of the pixels that differ between frames `a` and `b`,
    inside `region` and outside the `mask` boxes."""
    width, _, pa = a
    pb = b[2]
    left, top, right, bottom = compared_area(a, region)

    def same(y, x0, x1):
        return pa[(y * width + x0) * 3:(y * width + x1) * 3] == \
            pb[(y * width + x0) * 3:(y * width + x1) * 3]

    rows = {}
    for y in range(top, bottom):
        for lo, hi in row_spans(y, left, right, mask):
            if same(y, lo, hi):
                continue
            x0 = next(x for x in range(lo, hi) if not same(y, x, x + 1))
            x1 = next(x for x in range(hi - 1, lo - 1, -1) if not same(y, x, x + 1)) + 1
            if y in rows:
                x0, x1 = min(x0, rows[y][0]), max(x1, rows[y][1])
            rows[y] = (x0, x1)
    return rows


def bands(rows, frame):
    """Group changed rows into padded (x0, y0, x1, y1) boxes, one per run of
    nearby rows, each as wide as that run's changes."""
    width, height, _ = frame
    boxes = []
    for y in sorted(rows):
        x0, x1 = rows[y]
        if boxes and y - boxes[-1][3] <= ANIMATION_GAP:
            b = boxes[-1]
            boxes[-1] = [min(b[0], x0), b[1], max(b[2], x1), y + 1]
        else:
            boxes.append([x0, y, x1, y + 1])
    return [(max(x0 - ANIMATION_PAD, 0), max(y0 - ANIMATION_PAD, 0),
             min(x1 + ANIMATION_PAD, width), min(y1 + ANIMATION_PAD, height))
            for x0, y0, x1, y1 in boxes]


def is_blank(frame):
    rgb = frame[2]
    return rgb.count(0) == len(rgb)


def is_text_screen(frame):
    """Whether most of the frame is black, like the messages of the bootloader."""
    rgb = frame[2]
    return rgb.count(0) > len(rgb) * 0.8


def is_panic(frame):
    width, height, rgb = frame

    def colour(x, y):
        i = (y * width + x) * 3
        return rgb[i], rgb[i + 1], rgb[i + 2]

    def near(pixel, target):
        return all(abs(p - t) <= PANIC_TOLERANCE for p, t in zip(pixel, target))

    for y in range(0, height, PANIC_STEP):
        for x in range(0, width, PANIC_STEP):
            pixel = colour(x, y)
            if not (near(pixel, PANIC_BACKGROUND) or near(pixel, PANIC_WHITE)):
                return False
    x0, y0, x1, y1 = PANIC_TITLE
    return any(near(colour(x, y), PANIC_WHITE)
               for y in range(y0, min(y1, height)) for x in range(x0, min(x1, width)))


def parse_region(text):
    return tuple(int(v) for v in text.split(',')) if text else None


# ---- run directories -------------------------------------------------------

def run_dir(name):
    run = RUNS / name
    if not (run / 'launch.json').exists():
        raise Failure(f'no VM named {name!r}; see `ipodvm list`')
    return run


def pid_alive(pid):
    # A long-lived parent (the MCP server) must reap its exited QEMU children,
    # or they linger as zombies that still answer kill(pid, 0).
    try:
        if os.waitpid(pid, os.WNOHANG)[0] == pid:
            return False
    except ChildProcessError:
        pass
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def vm_pid(run):
    try:
        pid = int((run / 'pid').read_text())
    except (FileNotFoundError, ValueError):
        return None
    return pid if pid_alive(pid) else None


def next_shot(run, label):
    shots = run / 'shots'
    shots.mkdir(exist_ok=True)
    index = len(list(shots.glob('*.png')))
    safe = re.sub(r'[^A-Za-z0-9_-]+', '-', label).strip('-') or 'shot'
    return shots / f'{index:03d}-{safe}.png'


def clone_file(source, target):
    """Copy a disk image, sharing its blocks where the file system can."""
    flag = '-c' if sys.platform == 'darwin' else '--reflink=auto'
    subprocess.run(['cp', flag, str(source), str(target)], check=True)


def parse_layout(path):
    """Core base address and file offset from a core/layout.h or RepriseOS's
    payload/native/layout.h."""
    text = Path(path).read_text()
    for base_key, offset_key in (('CORE_BASE', 'CORE_FILE_OFFSET'),
                                 ('REPRISE_PAYLOAD_BASE', 'REPRISE_PAYLOAD_FILE_OFFSET'),
                                 ('CFW_PAYLOAD_BASE', 'CFW_PAYLOAD_FILE_OFFSET')):
        base = re.search(rf'#define\s+{base_key}\s+(0x[0-9a-fA-F]+)', text)
        offset = re.search(rf'#define\s+{offset_key}\s+(0x[0-9a-fA-F]+)', text)
        if base and offset:
            return int(base.group(1), 16), int(offset.group(1), 16)
    raise Failure(f'{path}: no core or payload layout macros found')


def find_layout(start):
    for directory in [start, *start.parents]:
        for relative in ('core/apple/native/layout.h', 'core/layout.h',
                         'payload/native/layout.h'):
            candidate = directory / relative
            if candidate.is_file():
                return candidate
    return None


def owner_label(name, cwd):
    """Window title naming the VM, where it was launched from and by which session."""
    try:
        top = subprocess.run(['git', 'rev-parse', '--show-toplevel'], cwd=cwd, text=True,
                             capture_output=True, check=True).stdout.strip()
        branch = subprocess.run(['git', 'branch', '--show-current'], cwd=cwd, text=True,
                                capture_output=True, check=True).stdout.strip()
        place = Path(top).name + (f' ({branch})' if branch else '')
    except (subprocess.CalledProcessError, FileNotFoundError):
        place = Path(cwd).name
    parts = [name, place]
    session = os.environ.get('CLAUDE_CODE_SESSION_ID')
    if session:
        parts.append(f'claude {session[:8]}')
    return ' · '.join(parts)


# ---- ELF symbols -----------------------------------------------------------

def elf_sections(data):
    shoff, = struct.unpack_from('<I', data, 0x20)
    shentsize, shnum = struct.unpack_from('<HH', data, 0x2e)
    return [struct.unpack_from('<IIIIIIIIII', data, shoff + i * shentsize)
            for i in range(shnum)]


def elf_functions(data):
    """Return [(addr, size, name)] for STT_FUNC symbols of a 32-bit LE ELF."""
    sections = elf_sections(data)
    functions = []
    for section in sections:
        if section[1] != 2:          # SHT_SYMTAB
            continue
        strtab = sections[section[6]]
        for offset in range(section[4], section[4] + section[5], 16):
            name, value, size, info, _, _ = struct.unpack_from('<IIIBBH', data, offset)
            if info & 0xf != 2 or value == 0:   # STT_FUNC
                continue
            start = strtab[4] + name
            label = data[start:data.index(b'\0', start)].decode()
            functions.append((value & ~1, size, label))
    return sorted(set(functions))


def elf_bytes(data, addr, length):
    for s in elf_sections(data):
        kind, sh_addr, sh_offset, sh_size = s[1], s[3], s[4], s[5]
        if kind == 1 and sh_addr <= addr and addr + length <= sh_addr + sh_size:
            return data[sh_offset + addr - sh_addr:sh_offset + addr - sh_addr + length]
    return None


def profile_symbols(elf, patterns, fns, image, base, file_offset):
    """Select watched functions and check the ELF describes this image's code."""
    entries = []
    if patterns is not None:
        data = Path(elf).read_bytes()
        if data[:4] != b'\x7fELF' or data[4] != 1 or data[5] != 1:
            raise Failure(f'{elf}: not a 32-bit little-endian ELF')
        # Linker interworking veneers only tail-jump to the real function.
        # Only code inside the loaded payload can be checked against the image.
        payload_end = base + len(image) - file_offset
        functions = [f for f in elf_functions(data)
                     if not re.fullmatch(r'__.+_from_(arm|thumb)', f[2])
                     and base <= f[0] < payload_end]
        patterns = patterns or ['*']    # --profile without globs: every function
        chosen = [f for f in functions if any(fnmatch.fnmatch(f[2], p) for p in patterns)]
        if not chosen:
            raise Failure(f'no functions in {elf} match {patterns}')
        payload = image[file_offset:]
        mismatched = []
        for addr, size, name in chosen:
            length = max(4, min(size, 16))
            if elf_bytes(data, addr, length) != payload[addr - base:addr - base + length]:
                mismatched.append(name)
        if mismatched:
            raise Failure(f'{elf} does not match the firmware payload '
                          f'({len(mismatched)} functions differ, e.g. '
                          f'{", ".join(mismatched[:5])}); rebuild or pass the matching ELF')
        entries += [(addr, name) for addr, _, name in chosen]
    for spec in fns or []:
        addr, _, name = spec.partition(':')
        entries.append((int(addr, 0), name or addr))
    unique = {}
    for addr, name in entries:      # aliases share an entry; keep the first name
        unique.setdefault(addr, name)
    return sorted(unique.items())


_REG = r'/r(?:[0-9]|1[0-2])'
HEAP_KIND = re.compile(rf'(?:alloc|free)(?:{_REG}){{0,2}}|realloc(?:(?:{_REG}){{2,3}})?')


HEAP_PRESET = TOOL / 'heap-hooks-2.0.5.txt'


def heap_hooks(specs):
    """Parse heap hooks "0xADDR:KIND[:NAME]"; [] means the stock 2.0.5 preset."""
    hooks = []
    if specs == []:
        for line in HEAP_PRESET.read_text().splitlines():
            line = line.split('#', 1)[0].strip()
            if line:
                addr, kind, *name = line.split(None, 2)
                hooks.append((addr, kind, name[0] if name else kind))
    else:
        for spec in specs or []:
            addr, _, rest = spec.partition(':')
            kind, _, name = rest.partition(':')
            hooks.append((addr, kind, name or kind))
    parsed = []
    for addr, kind, name in hooks:
        try:
            value = int(addr, 0)
        except ValueError:
            value = None
        if value is None or not HEAP_KIND.fullmatch(kind):
            raise Failure(f'bad heap hook {addr} {kind}; expected 0xADDR alloc[/SIZE[/HEAP]], '
                          'free[/PTR[/HEAP]] or realloc[/PTR/SIZE[/HEAP]] with registers r0-r12')
        parsed.append((value, kind, name))
    duplicates = sorted({a for a, _, _ in parsed if [p[0] for p in parsed].count(a) > 1})
    if duplicates:
        raise Failure(f'duplicate heap hooks: {", ".join(f"{a:#010x}" for a in duplicates)}')
    return parsed


def ensure_plugin():
    source = QEMU_ROOT / 'contrib/plugins/funcprof.c'
    if not PLUGIN.exists() or PLUGIN.stat().st_mtime < source.stat().st_mtime:
        subprocess.run(['make', '-C', str(PLUGIN_DIR), PLUGIN.name], check=True,
                       stdout=subprocess.DEVNULL)


# ---- test disks ------------------------------------------------------------

def fat_offset(disk):
    """Byte offset of the disk's FAT32 volume.

    iPod classic disks use 4 KiB sectors, so MBR LBAs are tried as both 512-
    and 4096-byte units and confirmed by the FAT32 boot-sector signature.
    """
    with open(disk, 'rb') as f:
        mbr = f.read(512)
        if mbr[510:512] != b'\x55\xaa':
            raise Failure(f'{disk}: no MBR')
        for i in range(4):
            lba, = struct.unpack_from('<I', mbr, 0x1be + 16 * i + 8)
            for sector in (4096, 512):
                if lba:
                    f.seek(lba * sector + 0x52)
                    if f.read(8) == b'FAT32   ':
                        return lba * sector
    raise Failure(f'{disk}: no FAT32 volume found')


def mtools(*command, check=True):
    """Run an mtools program on an iPod volume, whose media byte is 0xf2.

    mmd asks how to resolve an existing folder on the controlling terminal, even
    with stdin redirected, so every mmd call passes `-D s` (skip).
    """
    return subprocess.run(command, env=dict(os.environ, MTOOLS_SKIP_CHECK='1'),
                          stdin=subprocess.DEVNULL, capture_output=True, text=True, check=check)


def need_mtools():
    for tool in ('mcopy', 'mmd', 'mdeltree', 'mdir'):
        if not shutil.which(tool):
            raise Failure(f'{tool} not found; install mtools (brew install mtools)')


def copy_files(disk, copies):
    """Copy `(source, "/path/on/disk")` pairs onto `disk`; missing folders are created."""
    volume, installed = f'{disk}@@{fat_offset(disk)}', []
    for source, destination in copies:
        source = Path(source).expanduser().resolve()
        if not source.is_file():
            raise Failure(f'{source} is not a file')
        parts = destination.strip('/').split('/')
        folder = '::'
        for part in parts[:-1]:
            folder += f'/{part}'
            mtools('mmd', '-D', 's', '-i', volume, folder, check=False)
        try:
            mtools('mcopy', '-o', '-i', volume, str(source), f'{folder}/{parts[-1]}')
        except subprocess.CalledProcessError as error:
            raise Failure(f'could not copy {source} to {destination}: {error.stderr.strip()}')
        installed.append('/' + '/'.join(parts))
    return installed


def prepare_disk(base, out, themes=None, clean=True, copies=(), osos=None):
    """Clone `base` to `out`, install theme packs from `themes` and copy `copies`.

    `themes` mirrors the device's /themes tree (classic/default.bin,
    classic/dark.bin, <id>/theme.bin, ...); only .bin files are copied, as the
    installer does. With `clean`, existing /themes entries are removed first so
    stale packs from older catalogs cannot be discovered. `copies` are
    `(source, "/path/on/disk")` pairs; missing folders are created. `osos` is
    a decrypted firmware image for the firmware partition.
    """
    base, out = Path(base).expanduser().resolve(), Path(out).expanduser().resolve()
    if base == out:
        raise Failure('output must differ from the base disk')
    need_mtools()
    out.unlink(missing_ok=True)
    clone_file(base, out)
    volume = f'{out}@@{fat_offset(out)}'
    installed = []
    if themes:
        themes = Path(themes).expanduser().resolve()
        packs = sorted(p for p in themes.rglob('*.bin') if p.is_file())
        if not packs:
            raise Failure(f'no .bin packs under {themes}')
        mtools('mmd', '-D', 's', '-i', volume, '::/themes', check=False)
        if clean:
            listing = mtools('mdir', '-b', '-i', volume, '::/themes', check=False).stdout
            for entry in filter(None, (line.strip() for line in listing.splitlines())):
                tool = 'mdeltree' if entry.endswith('/') else 'mdel'
                mtools(tool, '-i', volume, entry.rstrip('/'))
            left = mtools('mdir', '-b', '-i', volume, '::/themes', check=False).stdout.strip()
            if left:
                raise Failure(f'could not clear /themes on {out}: {left}')
        for pack in packs:
            relative = pack.relative_to(themes)
            folder = '::/themes'
            for part in relative.parts[:-1]:
                folder += f'/{part}'
                mtools('mmd', '-D', 's', '-i', volume, folder, check=False)
            mtools('mcopy', '-o', '-i', volume, str(pack), f'{folder}/{relative.name}')
            installed.append(f'/themes/{relative.as_posix()}')
    installed += copy_files(out, copies)
    if osos:
        try:
            bootflash.install_firmware(out, Path(osos).expanduser())
        except bootflash.FlashError as error:
            raise Failure(str(error))
        installed.append('osos on the firmware partition')
    return {'disk': str(out), 'fat_offset': fat_offset(out), 'installed': installed}


def build_flash(updater, out, bootloader=None):
    """Write a boot flash image for `launch --flash`."""
    try:
        return bootflash.build(updater, out, bootloader)
    except bootflash.FlashError as error:
        raise Failure(str(error))


def find_loader(flash, firmware, loader, disk):
    """The loader.bin that goes with `firmware`, or None when Apple's boot loader is
    first in the flash and starts `firmware` from the firmware partition.

    Checks what `install_boot_files` needs, before a run is touched.
    """
    try:
        if not bootflash.has_bootloader(flash):
            if loader:
                raise Failure('this boot flash has no Rockbox bootloader, which reads '
                              'loader.bin')
            bootflash.firmware_place(disk, bootflash.plain_firmware(firmware))
            return None
    except bootflash.FlashError as error:
        raise Failure(str(error))
    loader = Path(loader).expanduser().resolve() if loader else firmware.with_name('loader.bin')
    if not loader.is_file():
        raise Failure(f'{loader} not found; pass the loader.bin of this firmware')
    need_mtools()
    fat_offset(disk)
    return loader


def install_boot_files(run, flash, firmware, loader):
    """Copy the boot flash to the run, and put `firmware` where it starts from: the
    RepriseOS folder of the run's disk with `loader`, else the firmware partition.
    """
    disk = run / 'disk.img'
    if loader:
        copy_files(disk, [(firmware, '/Reprise/Firmware/reprise.bin'),
                          (loader, '/Reprise/Firmware/loader.bin')])
    else:
        bootflash.install_firmware(disk, firmware)
    shutil.copyfile(flash, run / 'flash.nor')


def hold_boot_key(qmp, key):
    """Start a paused machine with `key` down, and let go after BOOT_KEY_SECONDS.

    QEMU takes keys only while the machine runs, so the key goes down right after
    the start, before the bootloader has set up the screen.
    """
    def send(down):
        qmp.execute('input-send-event', {'events': [{'type': 'key', 'data': {
            'down': down, 'key': {'type': 'qcode', 'data': key}}}]})
    qmp.cont()
    send(True)
    time.sleep(BOOT_KEY_SECONDS)
    send(False)


def display_layers(qmp):
    """The enabled layers of the display pipe. The start-up screens use none."""
    reply = qmp.hmp(f'xp /1wx {DISPLAY_CONTROL:#x}')
    return int(reply.split(':')[1], 16) & DISPLAY_LAYERS


# ---- lifecycle -------------------------------------------------------------

def launch(name, firmware, disk, layout=None, title=None, headless=False, pause=False,
           wait=True, boot_timeout=180, elf=None, profile=None, fns=None, trace=False,
           timeline=None, signpost=False, heap=None, symbols=None, cwd=None,
           power='adapter', persist=False, battery=None, record_audio=False,
           sysinfo=None, qemu_args=None, drive=None, cpu=None, cpu_mips=None,
           tasks=None, task_entries=None, accessory=None, flash=None, loader=None,
          boot_key=None):
    """Start a VM; with `wait`, return once the first screen is stable."""
    cwd = Path(cwd or Path.cwd())
    firmware = Path(firmware).expanduser().resolve()
    disk = Path(disk).expanduser().resolve()
    if sysinfo is not None:
        sysinfo = Path(sysinfo).expanduser().resolve()
        if not sysinfo.is_file() or sysinfo.stat().st_size != 0x120:
            raise Failure(f'{sysinfo} must be a 0x120-byte SysInfo block')
    if flash is None and (loader or boot_key):
        raise Failure('a loader and a boot key need a boot flash')
    if flash is not None:
        flash = Path(flash).expanduser().resolve()
        if not flash.is_file() or flash.stat().st_size != bootflash.FLASH_SIZE:
            raise Failure(f'{flash} is not a boot flash image')
        if sysinfo is not None:
            raise Failure('the boot loader writes the SysInfo block; leave out sysinfo or flash')
        if boot_key is not None and KEY_NAMES.get(boot_key, boot_key) not in VALID_KEYS:
            raise Failure(f'unknown boot key {boot_key!r}; use {sorted(KEY_NAMES)}')
        loader = find_loader(flash, firmware, loader, disk)
    layout = Path(layout) if layout else find_layout(cwd)
    if layout is None and elf:
        layout = find_layout(Path(elf).resolve().parent)
    if layout is None and (flash is None or elf):
        raise Failure('layout.h not found; run from a RepriseOS source tree '
                      'or pass a layout path')
    if profile is not None and not elf:
        raise Failure('profiling payload functions needs the matching payload.elf')
    if power not in POWER:
        raise Failure(f'unknown power {power!r}; use {sorted(POWER)}')
    if drive is not None and drive not in DRIVES:
        raise Failure(f'unknown drive {drive!r}; use {sorted(DRIVES)}')
    for item in accessory or ():
        if item not in ACCESSORIES:
            raise Failure(f'unknown accessory {item!r}; use {list(ACCESSORIES)}')
    for place, items in (('dock connector', {'radio', 'dock-mic', 'dock', 'tv-cable',
                                             'speakers'}),
                         ('headphone jack', {'headset', 'no-headphones'})):
        chosen = sorted(items & set(accessory or ()))
        if len(chosen) > 1:
            raise Failure(f'{" and ".join(chosen)} do not fit the {place} together')
    if cpu is not None and cpu not in CPU:
        raise Failure(f'unknown cpu {cpu!r}; use {list(CPU)}')
    if cpu_mips is not None and not 1 <= cpu_mips <= 1000000:
        raise Failure(f'cpu_mips must be 1 to 1000000, not {cpu_mips}')
    if cpu == 'host' and cpu_mips is not None:
        raise Failure('cpu_mips paces the CPU; leave out cpu host')
    if cpu_mips is None and cpu == 'ipod':
        cpu_mips = IPOD_MIPS
    if battery is not None and not 0 <= battery <= MAX_BATTERY:
        raise Failure(f'battery must be 0 to {MAX_BATTERY}, not {battery}')
    base, file_offset = parse_layout(layout) if layout else (None, None)
    if not QEMU.exists():
        raise Failure(f'{QEMU} missing; build QEMU first (see README.md)')

    RUNS.mkdir(exist_ok=True)
    run = RUNS / name
    if run.exists():
        if vm_pid(run):
            raise Failure(f'{name} is already running; quit it first')
        stop_usb_host(run)
        stop_accessory(run)
        shutil.rmtree(run)
    run.mkdir(parents=True)

    # The IMG1 header's size field names the resident body. A core asset
    # trailer can follow it, which the bootloader leaves on disk.
    image = firmware.read_bytes()
    if image[:7] == bootflash.IMAGE_MAGIC:
        image = image[:IMG1_HEADER + struct.unpack_from('<I', image, 0xC)[0]]
    if flash is None:
        (run / 'body.bin').write_bytes(image[IMG1_HEADER:])
        (run / 'payload.bin').write_bytes(image[file_offset:])
    if sysinfo is not None:
        shutil.copyfile(sysinfo, run / 'sysinfo.bin')
    # --disk is never written. Without `persist`,
    # -snapshot keeps guest writes off the clone too.
    clone_file(disk, run / 'disk.img')
    if flash is not None:
        install_boot_files(run, flash, firmware, loader)

    environment = dict(ENVIRONMENT, HLE_AUDIO_DISK=str(run / 'disk.img'))
    # The I2S model records every FIFO write while AUDIOWAV is set; the file
    # grows by 176 KB per second of playback, so only runs that ask get one.
    if record_audio:
        environment['AUDIOWAV'] = str(run / 'audio.wav')
        environment['AUDIOJACKWAV'] = str(run / 'headphones.wav')
    environment.pop('PMUCHARGER', None)
    if POWER[power]:
        environment['PMUCHARGER'] = POWER[power]
    environment.pop('PMUBATT', None)
    if battery is not None:
        environment['PMUBATT'] = str(battery)
    title = title or owner_label(name, cwd)
    # QEMU option values escape a comma by doubling it.
    # The machine's `sysinfo` property hands the OS a SysInfo block of our own,
    # e.g. one with the EU region flags set. The run's copy keeps the option
    # free of commas.
    machine = 'iPod-Classic' + (f',sysinfo={run / "sysinfo.bin"}' if sysinfo else '')
    if drive == 'ce-ata':
        machine += ',storage=ce-ata'
    # The far end of the USB cable: usbhost.py connects here on `usb plug`.
    machine += ',usb-host=usbhost'
    if flash is None:
        # A restart would need the boot loader, so it ends the VM's run.
        start = ['-kernel', str(run / 'body.bin'),
                 '-device', f'loader,file={run / "payload.bin"},addr={base:#010x},force-raw=on',
                 '-no-reboot']
    else:
        start = ['-drive', f'if=mtd,format=raw,file={run / "flash.nor"}']
        if boot_key:
            start.append('-S')
    command = [str(QEMU), '-name', title.replace(',', ',,'), '-M', machine, *start,
               '-drive', f'if=ide,format=raw,file={run / "disk.img"}',
               *([] if persist else ['-snapshot']),
               # The dock connector's serial line: serialhost.py connects here.
               '-chardev', f'socket,id=dock,path={run / "serial.sock"},server=on,wait=off',
               '-serial', 'chardev:dock', '-monitor', 'none',
               '-qmp', f'unix:{run / "qmp.sock"},server=on,wait=off',
               '-gdb', f'unix:{run / "gdb.sock"},server=on,wait=off',
               '-chardev', f'socket,id=usbhost,path={run / "usb.sock"},server=on,wait=off',
               '-no-shutdown',
               '-display', 'none' if headless else 'sdl',
               *[arg for value in DRIVES.get(drive, []) for arg in ('-global', value)],
               *(['-icount', f'mips={cpu_mips},align=on'] if cpu_mips else []),
               *(qemu_args or [])]
    # A windowed VM plays through the host's output; SDL is the build's only
    # live backend. The codec boots at -32 dB, so 20 dB of make-up gain gives a
    # normal desk level. Headless VMs stay silent.
    if not headless:
        environment.update(AUDIOLIVE='1', AUDIOGAIN='20',
                           SCREENSHOT_DIR=str(Path.home() / 'Desktop'),
                           SCREENSHOT_NAME=f'ipodvm-{name}')
        command += ['-audio', 'sdl']

    profiling = None
    hooks = heap_hooks(heap) if heap is not None else []
    if symbols and not hooks:
        raise Failure('--symbols names heap allocation sites; it needs --heap')
    if symbols:
        symbols = Path(symbols).expanduser().resolve()
        if not symbols.is_file():
            raise Failure(f'{symbols} not found')
    if tasks is not None:
        tasks = Path(tasks).expanduser().resolve()
        if not tasks.is_file():
            raise Failure(f'{tasks} not found')
    if profile is not None or fns or hooks:
        entries = profile_symbols(elf, profile, fns, image, base, file_offset)
        ensure_plugin()
        os.mkfifo(run / 'profile.ctl')
        plugin = [str(PLUGIN), f'ctl={run / "profile.ctl"}', f'out={run / "profile-exit.json"}']
        if entries:
            watched = run / 'profile.syms'
            watched.write_text(''.join(f'{addr:#010x} {label}\n' for addr, label in entries))
            plugin.append(f'syms={watched}')
        if hooks:
            hook_file = run / 'profile.heap'
            hook_file.write_text(''.join(f'{addr:#010x} {kind} {label}\n'
                                         for addr, kind, label in hooks))
            plugin.append(f'heaps={hook_file}')
        if trace:
            plugin.append('trace=on')
        if timeline:
            plugin.append(f'timeline={timeline}')
        if signpost:
            plugin.append('signpost=on')
        if tasks:
            plugin.append(f'tasks={tasks}')
        for spec in task_entries or []:
            plugin.append(f'entry={spec}')
        command += ['-plugin', ','.join(plugin)]
        profiling = {'functions': len(entries), 'heap_hooks': len(hooks),
                     'elf': str(Path(elf).resolve()) if elf else None,
                     'symbols': str(symbols) if symbols else None}

    record = {'title': title, 'command': command, 'environment': environment,
              'firmware': {'path': str(firmware), 'sha256': hashlib.sha256(image).hexdigest()},
              'disk': str(disk), 'layout': str(layout.resolve()) if layout else None,
              'flash': str(flash) if flash else None, 'boot_key': boot_key, 'profile': profiling,
              'power': power, 'persist': persist, 'record_audio': record_audio,
              'drive': drive, 'cpu_mips': cpu_mips,
              'battery': DEFAULT_BATTERY if battery is None else battery}
    (run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')

    with (run / 'qemu.log').open('w') as output:
        process = subprocess.Popen(command, env=dict(os.environ, **environment), stdout=output,
                                   stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                   start_new_session=True, cwd=run)
    (run / 'pid').write_text(str(process.pid))
    log(f'{name}: QEMU pid {process.pid}, run dir {run}')

    deadline = time.time() + 15
    while not (run / 'qmp.sock').exists():
        if process.poll() is not None:
            raise Failure(f'QEMU exited ({process.returncode}); see {run / "qemu.log"}:\n'
                          + (run / 'qemu.log').read_text()[-2000:])
        if time.time() > deadline:
            raise Failure('QMP socket did not appear')
        time.sleep(0.2)
    time.sleep(0.3)
    result = {'name': name, 'pid': process.pid, 'run': str(run), 'title': title,
              'profile': profiling, 'power': power,
              'disk': str(run / 'disk.img') if persist else None,
              'audio': str(run / 'audio.wav') if record_audio else None,
              'headphones': str(run / 'headphones.wav') if record_audio else None}
    for item in accessory or ():
        ACCESSORIES[item](name)
    if boot_key:
        with QMP(run) as qmp:
            hold_boot_key(qmp, KEY_NAMES.get(boot_key, boot_key))
    if not wait:
        result['state'] = 'booting'
        return result

    log(f'{name}: waiting for the first stable screen (boot takes ~45-75 s)...')
    started, previous, changed = time.time(), None, time.time()
    while True:         # an accessory needs QMP too, so not one client for all
        time.sleep(5)
        with QMP(run) as qmp:
            frame = qmp.frame()
            # The Apple logo stands still for longer than two polls. Rockbox, which
            # starts with Play held, has no logo and uses no layers.
            starting = (flash is not None and KEY_NAMES.get(boot_key, boot_key) != 's'
                        and not display_layers(qmp))
        current = None if is_blank(frame) else digest(frame)
        if current != previous:
            changed = time.time()
        elif current and not starting:
            break
        elif current and is_text_screen(frame) and time.time() - changed > BOOT_MESSAGE_WAIT:
            with QMP(run) as qmp:
                raise Failure(f'the bootloader stopped with a message; {qmp.shot("stopped")}')
        previous = current
        if time.time() - started > boot_timeout:
            raise Failure(f'no stable screen after {boot_timeout} s; '
                          f'take a screenshot and check {run / "qemu.log"}')
    with QMP(run) as qmp:
        if pause:
            qmp.stop()
        result.update(state='paused' if pause else 'running',
                      boot_seconds=round(time.time() - started), shot=str(qmp.shot('boot')))
    return result


def status(name):
    run = run_dir(name)
    record = json.loads((run / 'launch.json').read_text())
    cpu = None
    with QMP(run) as qmp:
        state = qmp.execute('query-status')['status']
        regs = qmp.registers()
        if record.get('cpu_mips'):
            cpu = {key: qmp.execute('qom-get', {'path': '/machine', 'property': prop})
                   for key, prop in (('mips', 'cpu-mips'), ('hz', 'cpu-hz'),
                                     ('late_ms', 'cpu-late-ms'))}
        video = None
        if 'video-status' in {p['name'] for p in qmp.execute('qom-list', {'path': '/machine'})}:
            text = qmp.execute('qom-get', {'path': '/machine', 'property': 'video-status'})
            video = {key: value if key == 'codec' else int(value)
                     for key, value in (item.split('=', 1) for item in text.split())}
    return {'name': name, 'state': state, 'asleep': asleep(regs), 'pid': vm_pid(run),
            'pc': f'{regs["pc"]:#010x}', 'lr': f'{regs["lr"]:#010x}',
            'title': record.get('title', ''), 'firmware': record['firmware'],
            'profile': record.get('profile'), 'power': record.get('power', 'adapter'),
            'persist': record.get('persist', False), 'speed': record.get('speed', 1),
            'hold': record.get('hold', False), 'drive': record.get('drive'), 'cpu': cpu,
            'video': video,
            'audio': str(run / 'audio.wav') if record.get('record_audio') else None,
            'battery': record.get('battery', DEFAULT_BATTERY), 'run': str(run)}


def set_power(name, power):
    """Plug in or unplug external power on a running VM."""
    if power not in POWER:
        raise Failure(f'unknown power {power!r}; use {sorted(POWER)}')
    run = run_dir(name)
    with QMP(run) as qmp:
        previous = qmp.execute('qom-get', {'path': '/machine', 'property': 'power'})
        qmp.execute('qom-set', {'path': '/machine', 'property': 'power', 'value': power})
        current = qmp.execute('qom-get', {'path': '/machine', 'property': 'power'})
    record = json.loads((run / 'launch.json').read_text())
    record['power'] = current
    (run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')
    return {'name': name, 'power': current, 'previous': previous}


def set_hold(name, on):
    """Move the Hold switch on a running VM (on = locked)."""
    run = run_dir(name)
    with QMP(run) as qmp:
        previous = qmp.execute('qom-get', {'path': '/machine', 'property': 'hold'})
        qmp.execute('qom-set', {'path': '/machine', 'property': 'hold', 'value': bool(on)})
        current = qmp.execute('qom-get', {'path': '/machine', 'property': 'hold'})
    record = json.loads((run / 'launch.json').read_text())
    record['hold'] = current
    (run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')
    return {'name': name, 'hold': current, 'previous': previous}


# ---- USB cable ----------------------------------------------------------------

def usb_host_pid(run):
    try:
        pid = int((run / 'usbhost.pid').read_text())
    except (FileNotFoundError, ValueError):
        return None
    return pid if pid_alive(pid) else None


def stop_usb_host(run):
    """End a run's USB host daemon, if one is left."""
    pid = usb_host_pid(run)
    if pid:
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, 15)
        for _ in range(50):
            if not pid_alive(pid):
                break
            time.sleep(0.1)


def _usb_call(run, request, timeout=600.0):
    import usbhost
    try:
        return usbhost.call(run, request, timeout)
    except usbhost.USBError as error:
        raise Failure(f'usb: {error}')
    except (FileNotFoundError, ConnectionRefusedError):
        raise Failure(f'{run.name}: no USB cable plugged in (usb plug first)')
    except socket.timeout:
        raise Failure(f'usb: no answer from the USB host in {timeout:.0f} s')


REPLUG_TIME = 3.0       # an iPod misses a cable that comes back sooner


def _usb_free(name):
    """The run, once its USB port is free. Remembers the power for usb_unplug."""
    run = run_dir(name)
    if usb_host_pid(run):
        raise Failure(f'{name}: a USB cable is already plugged in')
    record = json.loads((run / 'launch.json').read_text())
    with QMP(run) as qmp:
        previous = qmp.execute('qom-get', {'path': '/machine', 'property': 'power'})
    if previous != 'usb':
        record['power_before_usb'] = previous
        (run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')
    with contextlib.suppress(OSError):
        out = time.time() - (run / 'usb.unplugged').stat().st_mtime
        time.sleep(min(max(REPLUG_TIME - out, 0), REPLUG_TIME))
    return run


def _start_usb_host(run, program, *options):
    """Start what sits at the other end of the cable, and wait for its socket."""
    if not (run / 'usb.sock').exists():
        raise Failure(f'{run.name}: launched without a USB host link; relaunch it')
    (run / 'usbhost.sock').unlink(missing_ok=True)
    with (run / 'usbhost.log').open('a') as output:
        subprocess.Popen([sys.executable, str(TOOL / program), 'serve', str(run), *options],
                         stdout=output, stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, start_new_session=True)
    for _ in range(50):
        if (run / 'usbhost.sock').exists():
            return
        time.sleep(0.1)
    raise Failure(f'{run.name}: the USB host did not start; see {run / "usbhost.log"}')


def usb_plug(name, mount=True, charge_only=False):
    """Plug a USB cable into a running VM.

    VBUS goes on, then a host attaches, resets and enumerates the iPod and,
    with `mount`, sends what a Mac sends on mount, which starts disk mode.
    `charge_only` is a cable to a charger: VBUS alone.
    """
    run = _usb_free(name)
    if charge_only:
        result = set_power(name, 'usb')
        return {'name': name, 'cable': 'charger', 'power': result['power']}
    _start_usb_host(run, 'usbhost.py')
    set_power(name, 'usb')
    try:
        reply = _usb_call(run, {'cmd': 'plug', 'mount': mount})
    except Failure:
        with contextlib.suppress(Failure):
            usb_unplug(name)
        stop_usb_host(run)
        raise
    return {'name': name, 'cable': 'computer', **reply}


def usb_unplug(name):
    """Pull the USB cable: the host leaves, then VBUS goes off."""
    run = run_dir(name)
    reply = {}
    if usb_host_pid(run):
        reply = _usb_call(run, {'cmd': 'unplug'})
        for _ in range(50):
            if not usb_host_pid(run):
                break
            time.sleep(0.1)
    record = json.loads((run / 'launch.json').read_text())
    with QMP(run) as qmp:
        current = qmp.execute('qom-get', {'path': '/machine', 'property': 'power'})
    if current != 'usb':
        return {'name': name, 'power': current, 'state': reply.get('state', 'detached')}
    power = record.pop('power_before_usb', 'battery')
    (run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')
    result = set_power(name, power)
    (run / 'usb.unplugged').touch()
    return {'name': name, 'power': result['power'], 'previous': result['previous'],
            'state': reply.get('state', 'detached')}


def usb_status(name):
    run = run_dir(name)
    if not usb_host_pid(run):
        with QMP(run) as qmp:
            power = qmp.execute('qom-get', {'path': '/machine', 'property': 'power'})
        return {'name': name, 'cable': 'charger' if power == 'usb' else None,
                'state': 'detached'}
    state = _usb_call(run, {'cmd': 'status'})
    return {'name': name, 'cable': state.get('accessory', 'computer'), **state}


def usb_play(name, tone=None, wav=None, rate=None):
    """Send sound to an iPod that is a USB audio device."""
    run = run_dir(name)
    if tone is not None and wav:
        raise Failure('choose a tone or a WAV')
    if wav:
        wav = str(Path(wav).expanduser().resolve())
    return {'name': name, 'cable': 'computer',
            **_usb_call(run, {'cmd': 'play', 'tone': tone, 'wav': wav, 'rate': rate})}


def usb_silence(name):
    return {'name': name, 'cable': 'computer', **_usb_call(run_dir(name), {'cmd': 'silence'})}


def usb_eject(name):
    """Eject the volume as the Finder does; the iPod leaves disk mode."""
    run = run_dir(name)
    return {'name': name, **_usb_call(run, {'cmd': 'eject'})}


def usb_read(name, lba, count=1, out=None):
    """Read `count` blocks over USB mass storage, to `out` or as hex."""
    import base64
    run = run_dir(name)
    data = base64.b64decode(_usb_call(run, {'cmd': 'read', 'lba': lba, 'count': count})['data'])
    if out:
        Path(out).write_bytes(data)
        return {'name': name, 'lba': lba, 'bytes': len(data), 'out': str(out)}
    return {'name': name, 'lba': lba, 'bytes': len(data), 'hex': data[:512].hex()}


def usb_write(name, lba, source):
    """Write a file's bytes at block `lba` over USB mass storage."""
    import base64
    run = run_dir(name)
    data = Path(source).read_bytes()
    reply = _usb_call(run, {'cmd': 'write', 'lba': lba,
                            'data': base64.b64encode(data).decode()})
    return {'name': name, 'lba': lba, **reply}


# ---- Dock serial accessory ----------------------------------------------------

SERIAL_FORMAT = re.compile(r'^[5-8][NOEMS][12]$')
SERIAL_PROPERTIES = ('accessory', 'accessory-id', 'accessory-power', 'serial-rate',
                     'serial-format', 'serial-line')


def parse_serial_line(text):
    """The machine's serial-line property, `key=value` pairs, as a dict."""
    line = {}
    for item in text.split():
        key, _, value = item.partition('=')
        line[key] = int(value) if value.isdigit() else value
    return line


def serial_state(qmp):
    state = {prop: qmp.execute('qom-get', {'path': '/machine', 'property': prop})
             for prop in SERIAL_PROPERTIES}
    power = state['accessory-power'].split()
    return {'accessory': state['accessory'], 'id_ohms': state['accessory-id'],
            'accessory_power': power[0] == 'on', 'accessory_mv': int(power[1]),
            'host_rate': state['serial-rate'], 'host_format': state['serial-format'],
            'uart': parse_serial_line(state['serial-line'])}


def serial_configure(qmp, rate=None, fmt=None, ohms=None, present=None):
    """Set the far end's line and the accessory on an open QMP connection."""
    if fmt is not None and not SERIAL_FORMAT.match(fmt):
        raise Failure(f'format must look like 8N1 (data 5-8, parity N/O/E/M/S, '
                      f'stop 1-2), not {fmt!r}')
    if rate is not None:
        qmp.execute('qom-set', {'path': '/machine', 'property': 'serial-rate', 'value': rate})
    if fmt is not None:
        qmp.execute('qom-set', {'path': '/machine', 'property': 'serial-format', 'value': fmt})
    if ohms is not None:
        qmp.execute('qom-set', {'path': '/machine', 'property': 'accessory-id', 'value': ohms})
    if present is not None:
        qmp.execute('qom-set', {'path': '/machine', 'property': 'accessory',
                                'value': bool(present)})


def serial_plug(name, rate=None, fmt=None, ohms=None):
    """Plug a serial accessory into the dock connector of a running VM."""
    run = run_dir(name)
    if accessory_pid(run):
        raise Failure(f'{dock_accessory(run)} is in the dock connector; unplug it first')
    with QMP(run) as qmp:
        if 'tv-cable' in {p['name'] for p in qmp.execute('qom-list', {'path': '/machine'})}:
            if qmp.execute('qom-get', {'path': '/machine', 'property': 'tv-cable'}):
                raise Failure('a TV cable is in the dock connector; unplug it first')
        serial_configure(qmp, rate, fmt, ohms, present=True)
        state = serial_state(qmp)
    return {'name': name, 'socket': str(run / 'serial.sock'), **state}


def serial_unplug(name):
    run = run_dir(name)
    if accessory_pid(run):
        raise Failure(f'{dock_accessory(run)} is in the dock connector; unplug it with '
                      'its own command')
    with QMP(run) as qmp:
        serial_configure(qmp, present=False)
        state = serial_state(qmp)
    return {'name': name, **state}


def serial_status(name, rate=None, fmt=None, ohms=None):
    """Accessory and UART state; --rate/--format/--id change the far end first."""
    run = run_dir(name)
    with QMP(run) as qmp:
        serial_configure(qmp, rate, fmt, ohms)
        state = serial_state(qmp)
    return {'name': name, 'socket': str(run / 'serial.sock'), **state}


# ---- TV cable -----------------------------------------------------------------

TV_SIGNALS = ('composite', 's-video', 'component')


def tv_status(name):
    """The TV cable and the picture."""
    run = run_dir(name)
    cable = None
    if accessory_pid(run):
        state = _accessory_call(run, {'cmd': 'status'})
        cable = state if state['accessory'] == 'tv' else None
    with QMP(run) as qmp:
        text = qmp.execute('qom-get', {'path': '/machine', 'property': 'tv-status'})
    state = dict(item.split('=', 1) for item in text.split())
    return {'name': name, 'cable': state['cable'] == '1',
            'accepted': bool(cable and cable['authenticated']),
            'cable_state': cable['state'] if cable else None,
            'error': cable.get('error') if cable else None,
            'running': state['running'] == '1',
            'standard': state['standard'], 'output': state['output'],
            'scan': state['scan'], 'aspect': state['aspect'], 'fields': int(state['fields']),
            'layers': [] if state['layers'] == 'none' else state['layers'].split(',')}


def tv_plug(name, signal='composite', wait=30.0):
    """Connect a TV cable to a running VM."""
    if signal not in TV_SIGNALS:
        raise Failure(f'unknown cable {signal!r}; use {list(TV_SIGNALS)}')
    accessory_plug(name, 'tv', wait, signal=signal)
    return tv_status(name)


def tv_unplug(name):
    run = run_dir(name)
    if accessory_pid(run) and _accessory_call(run, {'cmd': 'status'})['accessory'] == 'tv':
        accessory_unplug(name, 'tv')
    else:       # left behind by a cable that ended without cleaning up
        with QMP(run) as qmp:
            qmp.execute('qom-set', {'path': '/machine', 'property': 'tv-cable', 'value': False})
    return tv_status(name)


# Firmware 2.0.5: the two calls of the accessory signature check in the handler
# of RetDevAuthenticationSignature. Both return 0 for a valid signature
# (reversing docs/2.0.5/iap-auth.md).
IAP_VERIFY_CALLS = {0x081893a8: 0xebfe923e, 0x081893fc: 0xebff3fbe}
IAP_ACCEPT = 0xe3a00000     # mov r0, #0


def iap_accept(run, accept):
    """Have the iPod accept any accessory signature, or check signatures again.

    Returns who decides: 'emulator', 'iPod', or 'firmware' where the running
    firmware has replaced a call itself. That call is left alone. A car and a
    dock accessory can ask at the same time: each leaves a file while it needs
    the calls skipped, and QMP admits one of them at a time."""
    decides = 'emulator' if accept else 'iPod'
    mine = run / f'.iap-accept-{os.getpid()}'
    with QMP(run) as qmp:
        if accept:
            mine.touch()
        else:
            mine.unlink(missing_ok=True)
            for other in run.glob('.iap-accept-*'):
                if pid_alive(int(other.name.rsplit('-', 1)[1])):
                    return 'emulator'
                other.unlink(missing_ok=True)
        running = qmp.running()
        try:
            with GDB(run) as gdb:           # pauses the guest
                for address, call in IAP_VERIFY_CALLS.items():
                    word = struct.unpack('<I', gdb.read(address, 4))[0]
                    if word not in (call, IAP_ACCEPT):
                        decides = 'firmware'
                        continue
                    gdb.write(address, struct.pack('<I', IAP_ACCEPT if accept else call))
        finally:
            if running:
                qmp.cont()
    return decides


def accessory_pid(run):
    try:
        pid = int((run / 'accessory.pid').read_text())
    except (FileNotFoundError, ValueError):
        return None
    return pid if pid_alive(pid) else None


def dock_accessory(run):
    """What the dock's serial line holds, for a message."""
    if not accessory_pid(run):
        return 'a serial accessory'
    kind = _accessory_call(run, {'cmd': 'status'})['accessory']
    return {'radio': 'the radio', 'microphone': 'a dock microphone',
            'tv': 'a TV cable', 'speakers': 'a speaker dock'}.get(kind, 'a dock')


def stop_accessory(run):
    """End a run's accessory daemon, if one is left."""
    pid = accessory_pid(run)
    if not pid:
        return
    with contextlib.suppress(ProcessLookupError):
        os.kill(pid, 15)
    for _ in range(100):
        if not pid_alive(pid):
            break
        time.sleep(0.05)
    else:       # it waits for QMP; the VM is about to go anyway
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, 9)
    for name in ('accessory.pid', 'accessory.sock'):
        (run / name).unlink(missing_ok=True)


def _accessory_call(run, request):
    import accessory
    try:
        return accessory.call(run, request)
    except accessory.AccessoryError as error:
        raise Failure(str(error))
    except (FileNotFoundError, ConnectionRefusedError):
        raise Failure(f'{run.name}: no such accessory plugged in')
    except socket.timeout:
        raise Failure('no answer from the accessory; see accessory.log')


def accessory_plug(name, kind, wait=30.0, **options):
    """Plug an accessory into the dock and wait until the iPod has accepted it."""
    run = run_dir(name)
    if accessory_pid(run):
        raise Failure(f'{dock_accessory(run)} is in the dock connector; unplug it first')
    with QMP(run) as qmp:
        for held, what in (('accessory', 'a serial accessory'), ('tv-cable', 'a TV cable')):
            if qmp.execute('qom-get', {'path': '/machine', 'property': held}):
                raise Failure(f'{what} is in the dock connector; unplug it first')
    (run / 'accessory.sock').unlink(missing_ok=True)
    log_path = run / 'accessory.log'
    with log_path.open('a') as output:
        process = subprocess.Popen(
            [sys.executable, str(TOOL / 'accessory.py'), 'serve', str(run), kind,
             json.dumps(options)], stdout=output, stderr=subprocess.STDOUT,
            stdin=subprocess.DEVNULL, start_new_session=True)
    deadline = time.time() + 40
    while not (run / 'accessory.sock').exists():
        if process.poll() is not None:
            raise Failure(log_path.read_text().strip().splitlines()[-1])
        if time.time() > deadline:
            stop_accessory(run)
            raise Failure(f'the accessory did not start; see {log_path}')
        time.sleep(0.1)
    deadline = time.time() + wait
    while True:
        state = _accessory_call(run, {'cmd': 'status'})
        if state['authenticated'] or 'refused' in state['state'] or time.time() > deadline:
            return {'name': name, **state}
        time.sleep(0.3)


def accessory_unplug(name, kind=None):
    run = run_dir(name)
    state = _accessory_call(run, {'cmd': 'status'})
    if kind and state['accessory'] != kind:
        raise Failure(f'the dock connector has no {kind} in it but {dock_accessory(run)}')
    _accessory_call(run, {'cmd': 'unplug'})
    for _ in range(300):
        if not accessory_pid(run):
            return {'name': name, 'accessory': None}
        time.sleep(0.1)
    raise Failure(f'the accessory did not stop; see {run / "accessory.log"}')


def accessory_request(name, kind, **request):
    """Pass one request to the plugged-in accessory."""
    run = run_dir(name)
    call, place = ((_usb_call, 'USB port') if kind == 'car' else
                   (_accessory_call, 'dock connector'))
    state = call(run, {'cmd': 'status'})
    found = state.get('accessory', 'computer')
    if found != kind:
        raise Failure(f'the {place} has no {kind} in it but: {found}')
    if request.get('cmd', 'status') != 'status':
        state = call(run, request)
    return {'name': name, **state}


def sound_spec(wav=None, tone=None, silence=False, live=False, level=None, beat=None,
               noise=None):
    """The machine's description of a microphone's sound (ipod_classic_audioin.h).
    None when nothing was asked for."""
    chosen = [what for what, on in (('wav', wav), ('tone', tone is not None), ('live', live),
                                    ('silence', silence)) if on]
    if len(chosen) > 1:
        raise Failure(f'choose one sound, not {" and ".join(chosen)}')
    kind = chosen[0] if chosen else None
    if kind is None:
        if level is None and beat is None and noise is None:
            return None
        kind = 'tone'
    if beat is not None and kind != 'tone':
        raise Failure('beat belongs to a tone')
    if noise is not None and kind not in ('tone', 'wav'):
        raise Failure('noise goes with a tone or a WAV')
    if level is not None and kind == 'silence':
        raise Failure('silence has no level')
    options = [('hz', tone), ('db', level), ('beat', beat), ('noise', noise)]
    spec = kind + ''.join(f',{key}={value:g}' for key, value in options if value is not None)
    if wav:
        path = Path(wav).expanduser().resolve()
        if not path.is_file():
            raise Failure(f'{path} not found')
        spec += f',path={path}'
    return spec


def load_station_file(path):
    try:
        return json.loads(Path(path).expanduser().read_text())
    except (OSError, ValueError) as error:
        raise Failure(f'{path}: {error}')


def radio_plug(name, stations=None, wait=30.0, tagging=False):
    """Plug in Apple's Radio Remote, or a radio that can also tag songs."""
    options = {} if stations is None else {'stations': load_station_file(stations)}
    return accessory_plug(name, 'radio', wait, tagging=tagging, **options)


HEADSET_BUTTONS = ('center', 'up', 'down')
# A remote's click, and the pause before the next one of a double click.
HEADSET_CLICK, HEADSET_CLICK_GAP = 0.1, 0.1


def _machine(run, **properties):
    with QMP(run) as qmp:
        for key, value in properties.items():
            qmp.execute('qom-set', {'path': '/machine', 'property': key.replace('_', '-'),
                                    'value': value})
        return {key: qmp.execute('qom-get', {'path': '/machine', 'property': key})
                for key in ('headset', 'headset-mic', 'headset-button')}


def mic_plug(name, where, sound=None, wait=30.0):
    """Plug in a microphone: `dock`, or `headset` with its remote."""
    sound = sound or 'tone'
    if where == 'dock':
        accessory_plug(name, 'microphone', wait, sound=sound)
        return mic_status(name)
    run = run_dir(name)
    if _machine(run)['headset']:
        raise Failure(f'{name}: a headset is already plugged in')
    _machine(run, headset_mic=sound)
    _machine(run, headset=True)
    return mic_status(name)


def _mic_where(name, run, where):
    """The microphone a command means: `where`, or the only one plugged in."""
    present = []
    if _machine(run)['headset']:
        present.append('headset')
    if accessory_pid(run) and \
            _accessory_call(run, {'cmd': 'status'})['accessory'] == 'microphone':
        present.append('dock')
    if where:
        if where not in present:
            raise Failure(f'{name}: no {"headset" if where == "headset" else "dock microphone"} '
                          'plugged in')
        return where
    if not present:
        raise Failure(f'{name}: no microphone plugged in')
    if len(present) > 1:
        raise Failure('two microphones are plugged in; name one with --dock or --headset')
    return present[0]


def mic_unplug(name, where=None):
    run = run_dir(name)
    if _mic_where(name, run, where) == 'dock':
        accessory_unplug(name, 'microphone')
    else:
        _machine(run, headset=False, headset_mic='silence')
    return mic_status(name)


def mic_sound(name, sound, where=None):
    """Change what a plugged-in microphone hears."""
    if not sound:
        raise Failure('name a sound')
    run = run_dir(name)
    if _mic_where(name, run, where) == 'dock':
        accessory_request(name, 'microphone', cmd='sound', sound=sound)
    else:
        _machine(run, headset_mic=sound)
    return mic_status(name)


def mic_press(name, button, count=1, hold=HEADSET_CLICK):
    """Press a button of the headset's remote `count` times."""
    if button not in HEADSET_BUTTONS:
        raise Failure(f'unknown button {button!r}; use {list(HEADSET_BUTTONS)}')
    if count < 1 or hold <= 0:
        raise Failure('count and hold must be positive')
    if not _machine(run_dir(name))['headset']:
        raise Failure(f'{name}: no headset plugged in')
    with QMP(run_dir(name)) as qmp:
        def held(value):
            qmp.execute('qom-set', {'path': '/machine', 'property': 'headset-button',
                                    'value': value})
        try:
            for click in range(count):
                if click:
                    time.sleep(HEADSET_CLICK_GAP)
                held(button)
                time.sleep(hold)
                held('none')
        finally:
            held('none')
    return {'name': name, 'button': button, 'count': count}


def mic_status(name):
    run = run_dir(name)
    machine = _machine(run)
    dock = _accessory_call(run, {'cmd': 'status'}) if accessory_pid(run) else None
    return {'name': name,
            'dock': dock if dock and dock['accessory'] == 'microphone' else None,
            'headset': {'sound': machine['headset-mic'], 'button': machine['headset-button']}
            if machine['headset'] else None}


DOCK_MODES = ('display', 'remote', 'transmitter')


def dock_plug(name, mode='display', wait=30.0):
    """Plug in a car kit or a dock. A display attaches to the iPod by itself."""
    return accessory_plug(name, 'dock', wait, mode=mode)


def dock_path(entries):
    """['albums:3', ...] as the picks a browse starts below."""
    path = []
    for entry in entries or ():
        category, _, index = entry.partition(':')
        if not index.isdigit():
            raise Failure(f'{entry!r}: write a pick as CATEGORY:INDEX, like albums:3')
        path.append([category, int(index)])
    return path


def dock_cover(name, out=None, kind='dock'):
    """Save the cover the iPod sends for the playing track as a PNG."""
    state = accessory_request(name, kind, cmd='cover')
    cover = state.pop('cover')
    width, height, row = cover['width'], cover['height'], cover['row']
    data = bytes.fromhex(cover.pop('pixels'))
    order = '<' if cover.pop('little_endian') else '>'
    lines = bytearray()
    for y in range(height):
        lines.append(0)
        for (pixel,) in struct.iter_unpack(order + 'H', data[y * row:y * row + width * 2]):
            lines += bytes(((pixel >> 11) * 255 // 31, (pixel >> 5 & 63) * 255 // 63,
                            (pixel & 31) * 255 // 31))

    def chunk(kind, body):
        return (struct.pack('>I', len(body)) + kind + body +
                struct.pack('>I', zlib.crc32(kind + body)))
    path = Path(out).expanduser().resolve() if out else run_dir(name) / 'dock-cover.png'
    path.write_bytes(b'\x89PNG\r\n\x1a\n' +
                     chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(bytes(lines))) + chunk(b'IEND', b''))
    return {**state, 'cover': str(path), 'width': width, 'height': height}


CAR_PROTOCOLS = ('iap1', 'iap2')


def car_plug(name, protocol=None, wait=30.0):
    """Plug the iPod into a car's USB port and wait until it has accepted the car.
    Without a protocol the car tries iAP2 first."""
    if protocol not in (None, *CAR_PROTOCOLS):
        raise Failure(f'unknown protocol {protocol!r}; use {list(CAR_PROTOCOLS)}')
    run = _usb_free(name)
    set_power(name, 'usb')
    try:
        _start_usb_host(run, 'headunit.py', json.dumps({'protocol': protocol}))
        deadline = time.time() + wait
        while True:
            state = accessory_request(name, 'car')
            if (state['state'] == 'ready' or 'refused' in state['state'] or
                    time.time() > deadline):
                return state
            time.sleep(0.3)
    except Failure:
        stop_usb_host(run)
        with contextlib.suppress(Failure):
            usb_unplug(name)
        raise


def car_unplug(name):
    run = run_dir(name)
    if not usb_host_pid(run) or _usb_call(run, {'cmd': 'status'}).get('accessory') != 'car':
        raise Failure('the USB port has no car in it')
    return usb_unplug(name)


def set_headphones(name, plugged):
    """Plug plain headphones into the jack, or leave it empty."""
    run = run_dir(name)
    if _machine(run)['headset']:
        raise Failure(f'{name}: a headset is in the jack; use `mic unplug --headset` first')
    with QMP(run) as qmp:
        qmp.execute('qom-set', {'path': '/machine', 'property': 'headphones', 'value': plugged})
    return headphones_status(name)


def headphones_status(name):
    run = run_dir(name)
    with QMP(run) as qmp:
        plain, headset = (qmp.execute('qom-get', {'path': '/machine', 'property': key})
                          for key in ('headphones', 'headset'))
    return {'name': name,
            'jack': 'headset' if headset else 'headphones' if plain else 'empty'}


# What `launch` can plug in before the iPod starts.
ACCESSORIES = {'radio': lambda name: accessory_plug(name, 'radio', wait=0),
               'dock-mic': lambda name: mic_plug(name, 'dock', wait=0),
               'dock': lambda name: dock_plug(name, wait=0),
               'tv-cable': lambda name: tv_plug(name, wait=0),
               'speakers': lambda name: accessory_plug(name, 'speakers', wait=0),
               'headset': lambda name: mic_plug(name, 'headset'),
               'no-headphones': lambda name: set_headphones(name, False)}


def set_battery(name, raw):
    """Set the raw battery reading (0-1023) on a running VM."""
    if not 0 <= raw <= MAX_BATTERY:
        raise Failure(f'battery must be 0 to {MAX_BATTERY}, not {raw}')
    run = run_dir(name)
    with QMP(run) as qmp:
        previous = qmp.execute('qom-get', {'path': '/machine', 'property': 'battery'})
        qmp.execute('qom-set', {'path': '/machine', 'property': 'battery', 'value': raw})
        current = qmp.execute('qom-get', {'path': '/machine', 'property': 'battery'})
    record = json.loads((run / 'launch.json').read_text())
    record['battery'] = current
    (run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')
    return {'name': name, 'battery': current, 'previous': previous}


def apply_speed(qmp, factor):
    """Set the machine's timer speed; return (previous, current)."""
    if not 1 <= factor <= MAX_SPEED:
        raise Failure(f'speed must be 1 to {MAX_SPEED}, not {factor}')
    previous = qmp.execute('qom-get', {'path': '/machine', 'property': 'speed'})
    qmp.execute('qom-set', {'path': '/machine', 'property': 'speed', 'value': factor})
    current = qmp.execute('qom-get', {'path': '/machine', 'property': 'speed'})
    record = json.loads((qmp.run / 'launch.json').read_text())
    record['speed'] = current
    (qmp.run / 'launch.json').write_text(json.dumps(record, indent=2) + '\n')
    return previous, current


@contextlib.contextmanager
def speed_for(qmp, factor):
    """Run the block at `factor` (None: unchanged), then restore the previous speed."""
    if factor is None:
        yield
        return
    previous, _ = apply_speed(qmp, factor)
    try:
        yield
    finally:
        apply_speed(qmp, previous)


def set_speed(name, factor):
    """Run guest time `factor` times faster on a running VM (1 = real time)."""
    with QMP(run_dir(name)) as qmp:
        previous, current = apply_speed(qmp, factor)
    return {'name': name, 'speed': current, 'previous': previous}


def list_vms():
    if not RUNS.exists():
        return []
    vms = []
    for run in sorted(RUNS.iterdir()):
        if (run / 'launch.json').exists():
            record = json.loads((run / 'launch.json').read_text())
            pid = vm_pid(run)
            vms.append({'name': run.name, 'running': pid is not None, 'pid': pid,
                        'title': record.get('title', ''), 'run': str(run)})
    return vms


def quit_vm(name):
    run = run_dir(name)
    stop_usb_host(run)
    stop_accessory(run)
    pid = vm_pid(run)
    if pid is None:
        return {'name': name, 'state': 'not running'}
    with QMP(run) as qmp:
        try:
            qmp.execute('quit')
        except Failure:
            pass
    for _ in range(50):
        if not pid_alive(pid):
            return {'name': name, 'state': 'stopped'}
        time.sleep(0.1)
    raise Failure(f'{name}: QEMU pid {pid} still running 5 s after quit')


def private_size(path):
    """Bytes only this file holds on APFS (clones share the rest), or None."""
    class AttrList(ctypes.Structure):
        _fields_ = [('bitmapcount', ctypes.c_ushort), ('reserved', ctypes.c_uint16),
                    ('commonattr', ctypes.c_uint32), ('volattr', ctypes.c_uint32),
                    ('dirattr', ctypes.c_uint32), ('fileattr', ctypes.c_uint32),
                    ('forkattr', ctypes.c_uint32)]
    returned, private = 0x80000000, 0x8   # ATTR_CMN_RETURNED_ATTRS, ATTR_CMNEXT_PRIVATESIZE
    request = AttrList(5, 0, returned, 0, 0, 0, private)
    buffer = ctypes.create_string_buffer(64)
    libc = ctypes.CDLL(None)
    # FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED
    if libc.getattrlist(str(path).encode(), ctypes.byref(request), buffer, len(buffer), 0x21):
        return None
    attributes = struct.unpack_from('<5I', buffer, 4)
    return struct.unpack_from('<q', buffer, 24)[0] if attributes[4] & private else None


def run_usage(run):
    """(allocated, private) bytes of a run directory."""
    allocated = private = 0
    for path in run.rglob('*'):
        if path.is_file() and not path.is_symlink():
            blocks = path.lstat().st_blocks * 512
            allocated += blocks
            size = private_size(path) if sys.platform == 'darwin' else None
            private += blocks if size is None else size
    return allocated, private


def prune(days=7.0, names=None, dry_run=False):
    """Delete stopped runs launched more than `days` ago, or the named stopped runs."""
    if names:
        runs = [run_dir(name) for name in names]
    else:
        cutoff = time.time() - days * 86400
        runs = [r for r in sorted(RUNS.iterdir()) if (r / 'launch.json').exists()
                and (r / 'launch.json').stat().st_mtime < cutoff] if RUNS.exists() else []
    removed, kept, freed = [], [], 0
    for run in runs:
        if vm_pid(run):
            kept.append(run.name)
            continue
        allocated, private = run_usage(run)
        removed.append({'name': run.name, 'allocated': allocated, 'private': private})
        freed += private
        if not dry_run:
            stop_usb_host(run)
            shutil.rmtree(run)
    return {'removed': removed, 'running_kept': kept, 'private_bytes': freed,
            'dry_run': dry_run}


def resume(name, seconds=None, speed=None):
    """Resume; with `seconds`, run that many host seconds (at `speed`, then
    restored) and pause again."""
    with QMP(run_dir(name)) as qmp:
        if seconds:
            with speed_for(qmp, speed):
                qmp.run_for(seconds)
            return {'name': name, 'state': 'paused', 'ran_seconds': seconds}
        qmp.cont()
    return {'name': name, 'state': 'running'}


def pause(name):
    with QMP(run_dir(name)) as qmp:
        qmp.stop()
    return {'name': name, 'state': 'paused'}


def hmp(name, line):
    with QMP(run_dir(name)) as qmp:
        return qmp.hmp(line)


def screenshot(name, output=None, tv=False):
    run = run_dir(name)
    with QMP(run) as qmp:
        if tv:
            state = qmp.execute('qom-get', {'path': '/machine', 'property': 'tv-status'})
            if not state.startswith('cable=1 running=1 '):
                raise Failure('no TV picture: the cable is out or TV out is off')
        path = Path(output).resolve() if output else next_shot(run, 'tv' if tv else 'shot')
        return {'shot': str(qmp.png(path, tv))}


# ---- input -----------------------------------------------------------------

def asleep(regs):
    return regs.get('pc', 0) in STANDBY_WFI


# OSOS 2.0.5: PowerController_Instance, PowerController_sleep_after_wake,
# Hibernate_WriteHeader and Hibernate_Resume (reversing/symbols/osos-2.0.5).
# The two instructions of the final IRAM spin loop are shared with shutdown.
POWER_CONTROLLER = 0x089d4e18
SLEEP_AFTER_WAKE = 0xc4
HIBERNATE_LOOP = (0x22000594, 0x22000598)
HIBERNATE_RESUME = 0x080d257c
DRAM_BASE = 0x08000000
DRAM_SIZE = 0x04000000


def hibernate(name):
    """Ask the idle sleep handler to enter requested sleep on the next wake."""
    run = run_dir(name)
    with QMP(run) as qmp:
        if not asleep(qmp.registers()):
            raise Failure('enter standby first: power battery, then wait --until asleep')
        with GDB(run) as gdb:
            if not asleep(gdb.registers()):
                raise Failure('guest left standby')
            controller, = struct.unpack('<I', gdb.read(POWER_CONTROLLER, 4))
            if not DRAM_BASE <= controller < DRAM_BASE + DRAM_SIZE - SLEEP_AFTER_WAKE:
                raise Failure('invalid PowerController for firmware 2.0.5')
            gdb.write(controller + SLEEP_AFTER_WAKE, bytes([1]))
        qmp.cont()
        qmp.hmp('sendkey w 200')
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if qmp.registers()['pc'] in HIBERNATE_LOOP:
                qmp.stop()
                return {'name': name, 'state': 'paused in the IRAM sleep loop'}
            time.sleep(0.1)
        raise Failure('firmware did not reach the IRAM sleep loop')


def wake_hibernate(name):
    """Stand in for the bootloader only at the 2.0.5 hibernation handoff."""
    run = run_dir(name)
    with QMP(run) as qmp:
        if qmp.registers()['pc'] not in HIBERNATE_LOOP:
            raise Failure('guest is not in the IRAM sleep loop')
        with GDB(run) as gdb:
            header = struct.unpack('<5I', gdb.read(DRAM_BASE, 20))
            if (gdb.registers()['pc'] not in HIBERNATE_LOOP or
                    header[:3] != (0x68696265, 1, 1) or header[4] != HIBERNATE_RESUME):
                raise Failure('missing firmware 2.0.5 hibernation header')
            gdb.set_register(REGISTER_NUMBERS['pc'], HIBERNATE_RESUME)
        qmp.cont()
    return {'name': name, 'state': 'running', 'entry': 'Hibernate_Resume'}


def check_panic(qmp, frame):
    """Raise Panic, naming a screenshot, if `frame` is the payload's OS PANIC screen."""
    if is_panic(frame):
        raise Panic(f'the iPod crashed (OS PANIC); {qmp.shot("panic")}')


def settle_frame(qmp, before, limit, region=None, floor=0.0, mask=()):
    """Poll the running guest until the frame (or region, outside `mask`)
    differs from `before` and the next SETTLE_HOLDS polls match it, but no
    sooner than `floor` and no later than `limit` seconds. Return the last
    digest. Raise Panic if the payload's panic screen appears."""
    started = time.monotonic()
    changed, holds = None, 0
    while True:
        time.sleep(POLL)
        frame = qmp.frame()
        check_panic(qmp, frame)
        current = digest(frame, region, mask)
        if current != before:
            holds = holds + 1 if current == changed else 0
            changed = current
        elapsed = time.monotonic() - started
        if (holds >= SETTLE_HOLDS and elapsed >= floor) or elapsed >= limit:
            return current


def press(qmp, keys, pause=False, region=None, mask=()):
    """Resume, send each key and wait for the screen to settle; pause afterwards
    if asked. A key that changes nothing waits its full limit."""
    keys = [KEY_NAMES.get(k, k) for k in keys]
    unknown = [k for k in keys if k not in VALID_KEYS]
    if unknown:
        raise Failure(f'unknown keys {unknown}; use {sorted(VALID_KEYS)}')
    check_panic(qmp, qmp.frame())
    qmp.cont()
    for key in keys:
        before = digest(qmp.frame(), region, mask)
        qmp.hmp(f'sendkey {key} 200')
        settle_frame(qmp, before, WHEEL_WAIT if key in WHEEL_KEYS else BUTTON_WAIT, region,
                     KEY_FLOOR, mask)
    if pause:
        qmp.stop()


def key(name, keys, pause=False):
    run = run_dir(name)
    with QMP(run) as qmp:
        before = digest(qmp.frame())
        woke = asleep(qmp.registers())
        press(qmp, keys, pause)
        changed = digest(qmp.frame()) != before
        result = {'shot': str(qmp.shot('-'.join(keys))), 'changed': changed}
        if woke:
            result['woke'] = True
    return result


def animated_boxes(qmp, first, region=None):
    """Run the guest for ANIMATION_SAMPLES polls and return boxes around the
    parts of the frame (or region) that changed from `first` on their own."""
    qmp.cont()
    rows = {}
    for _ in range(ANIMATION_SAMPLES):
        time.sleep(POLL)
        for y, (x0, x1) in changed_rows(first, qmp.frame(), region).items():
            rows[y] = (min(x0, rows[y][0]), max(x1, rows[y][1])) if y in rows else (x0, x1)
    return bands(rows, first)


def masked_fraction(frame, region, mask):
    left, top, right, bottom = compared_area(frame, region)
    total = (right - left) * (bottom - top)
    kept = sum(hi - lo for y in range(top, bottom) for lo, hi in row_spans(y, left, right, mask))
    return 1 - kept / total if total else 0.0


def press_verified(qmp, which, region=None, attempts=3, settle=25.0, touch=('q', 'e')):
    """Press Select/Menu until the frame (or region) changes, retrying safely.

    Areas that animate on their own are sampled first and ignored, so a
    marquee cannot pass for a landed press. A small change is sampled again
    before it counts, in case the marquee was paused during the first sample.
    If most of the screen animates, the press is sent once and not verified.

    An unchanged frame gets up to `settle` more seconds of guest time first
    (slow screens), returning as soon as the change has settled. A retry
    follows a wheel touch only if the touch left the frame unchanged;
    otherwise the first press may have landed late, or the touch moved the
    selection, and retrying could double-apply.

    Returns {'attempts', 'animated' (masked X, Y, W, H boxes), 'warning'?}.
    """
    key_name = KEY_NAMES.get(which, which)
    first = qmp.frame()
    mask = animated_boxes(qmp, first, region)

    def result(attempt, **extra):
        return {'attempts': attempt,
                'animated': [[x0, y0, x1 - x0, y1 - y0] for x0, y0, x1, y1 in mask], **extra}

    if masked_fraction(first, region, mask) > MAX_ANIMATED:
        press(qmp, [key_name], region=region)
        return result(1, warning=f'{which}: most of the screen animates on its own, so the '
                                 f'press was sent once without verifying it landed')
    before_frame = qmp.frame()
    before = digest(before_frame, region, mask)

    def landed():
        nonlocal before
        after = qmp.frame()
        rows = changed_rows(before_frame, after, region, mask)
        if not rows:
            return False
        if max(rows) - min(rows) < SMALL_CHANGE and min(rows) >= TITLE_BAR:
            mask.extend(animated_boxes(qmp, after, region))
            before = digest(before_frame, region, mask)
            return bool(changed_rows(before_frame, after, region, mask))
        return True

    for attempt in range(1, attempts + 1):
        press(qmp, [key_name], region=region, mask=mask)
        if landed():
            return result(attempt)
        if settle_frame(qmp, before, settle, region, mask=mask) != before and landed():
            return result(attempt)
        if attempt == attempts:
            raise Failure(f'{which}: screen unchanged after {attempt} attempts; '
                          f'{qmp.shot(which + "-dropped")}')
        press(qmp, list(touch), region=region, mask=mask)
        if digest(qmp.frame(), region, mask) != before:
            raise Failure(f'{which}: the wheel touch changed the screen, so the first press '
                          f'may have landed late or the list was at an edge; not retrying. '
                          f'Check {qmp.shot(which + "-touch-changed")}')
        log(f'{which}: attempt {attempt} looked dropped; retrying')
    return result(attempts)


def button(name, which, region=None, attempts=3, settle=25.0, pause=False):
    run = run_dir(name)
    with QMP(run) as qmp:
        verified = press_verified(qmp, which, region, attempts, settle)
        if pause:
            qmp.stop()
        result = {'shot': str(qmp.shot(which)), 'attempts': verified['attempts']}
        if verified['animated']:
            result['animated'] = verified['animated']
        if 'warning' in verified:
            result['warning'] = verified['warning']
        return result


ASLEEP_SPEED = 16


def wait(name, until='stable', timeout=60.0, interval=2.0, region=None, pause=False,
         speed=None):
    """Run the guest until the frame differs from the start, two polls match, or
    the firmware is in standby (`until='asleep'`). `speed` applies for the wait
    and is restored afterwards; `until='asleep'` defaults to ASLEEP_SPEED."""
    if speed is None and until == 'asleep':
        speed = ASLEEP_SPEED
    run = run_dir(name)
    with QMP(run) as qmp, speed_for(qmp, speed):
        start = previous = digest(qmp.frame(), region)
        started = time.time()
        qmp.cont()
        try:
            while time.time() - started < timeout:
                if until == 'asleep' and asleep(qmp.registers()):
                    break
                time.sleep(interval)
                frame = qmp.frame()
                check_panic(qmp, frame)
                current = digest(frame, region)
                if until == 'change' and current != start:
                    break
                if until == 'stable' and current == previous:
                    break
                previous = current
            else:
                raise Failure(f'screen did not {until} within {timeout} s')
        finally:
            if pause:
                qmp.stop()
        return {'shot': str(qmp.shot(f'wait-{until}')),
                'seconds': round(time.time() - started, 1)}


# ---- debugging -------------------------------------------------------------

def parse_address(text):
    try:
        return int(str(text), 0)
    except ValueError:
        raise Failure(f'bad number {text!r}: use decimal or 0x hex') from None


def parse_hex(text):
    try:
        data = bytes.fromhex(text)
    except ValueError:
        data = b''
    if not data:
        raise Failure(f'bad hex bytes {text!r}, e.g. 1eff2fe1')
    return data


def parse_point(text):
    """`ADDR` (odd = Thumb), `hw:ADDR`, or `w:`/`r:`/`a:ADDR[:LEN]` -> (kind, address, length)."""
    match = re.fullmatch(r'(?:(hw|w|r|a):)?(\w+)(?::(\w+))?', text.lower())
    if not match or (match[3] and match[1] in (None, 'hw')):
        raise Failure(f'bad point {text!r}: use ADDR, hw:ADDR, or w:/r:/a:ADDR[:LEN]')
    prefix, address = match[1], parse_address(match[2])
    if prefix in (None, 'hw'):
        return (POINT_KINDS.get(prefix, 0), address & ~1, 2 if address & 1 else 4)
    return (POINT_KINDS[prefix], address, parse_address(match[3]) if match[3] else 4)


def format_point(point):
    kind, address, length = point
    names = {0: 'break', 1: 'hw break', 2: 'write watch', 3: 'read watch', 4: 'access watch'}
    return f'{names[kind]} {address:#010x}' + (f'/{length}' if kind >= 2 else '')


def hex_words(data, address):
    """Little-endian 32-bit words, four per line."""
    words = struct.unpack_from(f'<{len(data) // 4}I', data)
    return [f'{address + 4 * i:#010x}: ' + ' '.join(f'{w:08x}' for w in words[i:i + 4])
            for i in range(0, len(words), 4)]


def parse_dump(text, regs):
    """`ADDR:LEN` or `REG:LEN` (e.g. r0:64, sp:128)."""
    where, _, length = text.partition(':')
    base = regs[where.lower()] if where.lower() in REGISTER_NUMBERS else parse_address(where)
    return base, parse_address(length) if length else 64


def snapshot(gdb, stop, points, dumps, stack):
    regs = gdb.registers()
    pc = regs['pc']
    hit = next((p for p in points if p[0] >= 2 and stop.get('watch') is not None
                and p[1] <= stop['watch'] < p[1] + p[2]), None)
    hit = hit or next((p for p in points if p[0] < 2 and p[1] == pc), None)
    state = {'point': format_point(hit) if hit else None,
             'registers': {k: f'{v:#010x}' for k, v in regs.items() if k not in ('r13', 'r14', 'r15')}}
    if 'watch' in stop:
        state['watch'] = f'{stop["watch"]:#010x}'
    memory = [(regs['sp'], stack)] if stack else []
    memory += [parse_dump(d, regs) for d in dumps or ()]
    state['memory'] = {f'{base:#010x}': hex_words(gdb.read(base, length), base)
                       for base, length in memory}
    return state


def peek(name, address, length=64):
    address = parse_address(address)
    with GDB(run_dir(name)) as gdb:
        data = gdb.read(address, length)
    return {'address': f'{address:#010x}', 'hex': data.hex(), 'words': hex_words(data, address)}


def poke(name, address, data):
    """Write bytes while paused; the reply keeps the original bytes for undoing the patch."""
    address = parse_address(address)
    with GDB(run_dir(name)) as gdb:
        before = gdb.read(address, len(data))
        gdb.write(address, data)
        after = gdb.read(address, len(data))
    if after != data:
        raise Failure(f'{address:#010x}: wrote {data.hex()}, read back {after.hex()}')
    return {'address': f'{address:#010x}', 'before': before.hex(), 'after': after.hex()}


def poke_bytes(values, words=False):
    if words:
        return b''.join(struct.pack('<I', parse_address(v)) for v in values)
    return parse_hex(''.join(values))


def set_register(name, register, value):
    number = REGISTER_NUMBERS.get(register.lower())
    if number is None:
        raise Failure(f'unknown register {register!r}; use r0-r15, sp, lr, pc or cpsr')
    with GDB(run_dir(name)) as gdb:
        gdb.set_register(number, parse_address(value))
        return {'register': register, 'value': f'{gdb.register(number):#010x}'}


def step(name, count=1):
    with GDB(run_dir(name)) as gdb:
        pcs = []
        for _ in range(count):
            gdb.step()
            pcs.append(f'{gdb.registers()["pc"]:#010x}')
        state = snapshot(gdb, {}, [], (), 0)
    return {'pcs': pcs, 'registers': state['registers']}


def debug_break(name, points, keys=None, timeout=60.0, dumps=None, stack=64, hits=1):
    """Run until a breakpoint or watchpoint hits, `hits` times, and report the state at each.

    Keys are sent over QMP while the guest runs. Points are removed before
    returning and the guest is left paused, also on a timeout.
    """
    points = [parse_point(p) for p in points]
    keys = [KEY_NAMES.get(k, k) for k in keys or ()]
    unknown = [k for k in keys if k not in VALID_KEYS]
    if unknown:
        raise Failure(f'unknown keys {unknown}; use {sorted(VALID_KEYS)}')
    run = run_dir(name)
    result = {'points': [format_point(p) for p in points], 'hits': []}
    with QMP(run) as qmp, GDB(run) as gdb:
        inserted = []
        running = False
        try:
            for point in points:
                gdb.insert(point)
                inserted.append(point)
            deadline = time.time() + timeout
            while len(result['hits']) < hits:
                if result['hits']:
                    for point in inserted:      # step off the point that stopped us
                        gdb.remove(point)
                    gdb.step()
                    for point in inserted:
                        gdb.insert(point)
                gdb.send('c')
                running = True
                stop = None
                for key in (keys if not result['hits'] else ()):
                    qmp.hmp(f'sendkey {key} 200')
                    stop = gdb.wait_stop(KEY_GAP)
                    if stop:
                        break
                stop = stop or gdb.wait_stop(max(0.0, deadline - time.time()))
                if stop is None:
                    break
                running = False
                result['hits'].append(snapshot(gdb, stop, points, dumps, stack))
        finally:
            if running:
                gdb.interrupt()
            for point in inserted:
                gdb.remove(point)
        result['hit'] = bool(result['hits'])
        if not result['hit']:
            regs = gdb.registers()
            result.update(pc=f'{regs["pc"]:#010x}', lr=f'{regs["lr"]:#010x}')
        result['shot'] = str(qmp.shot('break'))
    return result


# ---- profiling --------------------------------------------------------------

def fn_specs(fns, fn_file=None):
    """`--fn` specs plus the `0xADDR NAME` lines of a file, as 0xADDR:NAME specs."""
    specs = list(fns or [])
    if fn_file:
        for line in Path(fn_file).expanduser().read_text().splitlines():
            parts = line.split(None, 1)
            if not parts or parts[0].startswith('#'):
                continue
            specs.append(f'{parts[0]}:{parts[1].strip() if len(parts) > 1 else parts[0]}')
    return specs or None


def profile_send(run, *lines):
    ctl = run / 'profile.ctl'
    if not ctl.exists():
        raise Failure(f'{run.name} was launched without profiling')
    try:
        fd = os.open(ctl, os.O_WRONLY | os.O_NONBLOCK)
    except OSError as error:
        raise Failure(f'profiler control not listening ({error})')
    with os.fdopen(fd, 'w') as stream:
        stream.write(''.join(line + '\n' for line in lines))


_symbol_tables = {}


def symbol_table(profiling):
    """Sorted [(start, end, name, entry)] code ranges from the payload ELF and a Ghidra
    functions.jsonl (whose functions may span several ranges). Unreadable sources and
    malformed lines are skipped."""
    sources = [Path(p) for p in (profiling.get('elf'), profiling.get('symbols')) if p]
    key = tuple((str(p), p.stat().st_mtime) for p in sources if p.is_file())
    if key in _symbol_tables:
        return _symbol_tables[key]
    ranges = []
    elf = profiling.get('elf')
    if elf and Path(elf).is_file():
        try:
            ranges += [(addr, addr + max(size, 1), name, addr)
                       for addr, size, name in elf_functions(Path(elf).read_bytes())
                       if not re.fullmatch(r'__.+_from_(arm|thumb)', name)]
        except (OSError, struct.error, ValueError, IndexError):
            log(f'cannot read symbols from {elf}')
    symbols = profiling.get('symbols')
    if symbols and Path(symbols).is_file():
        with open(symbols) as stream:
            for line in stream:
                try:
                    entry = json.loads(line)
                    props = entry['properties']['additionalProperties']
                    name, start = props['name'], int(props['location'], 16)
                    for location in entry['locations']:
                        address = location['physicalLocation']['address']
                        begin = address['absoluteAddress']
                        ranges.append((begin, begin + address.get('length', 1), name, start))
                except (ValueError, KeyError, TypeError):
                    continue
    _symbol_tables[key] = table = sorted(ranges)
    return table


def symbolize(ret, table):
    """name+0xoff (from the function entry) for a return address, looked up by the
    call before it; None if no range contains it."""
    addr = ret - 1
    i = bisect.bisect_right(table, (addr, float('inf'), '', 0)) - 1
    while i >= 0 and table[i][0] > addr - 0x10000:     # ranges may overlap
        start, end, name, entry = table[i]
        if start <= addr < end:
            return f'{name}+{ret - entry:#x}'
        i -= 1
    return None


def name_heap_sites(run, data):
    try:
        profiling = json.loads((run / 'launch.json').read_text()).get('profile') or {}
    except (OSError, ValueError):
        return
    table = symbol_table(profiling)
    for site in data['heap']['sites']:
        site['name'] = symbolize(int(site['addr'], 16), table)


def heap_views(data, top=25):
    """Summary of a dump's heap section: totals plus the top sites by allocation,
    by live bytes held and by leaked bytes, and the top watched functions."""
    heap = data['heap']
    sites = heap['sites']

    def ranked(key, fields):
        rows = sorted((s for s in sites if s[key]), key=lambda s: s[key], reverse=True)
        return [{k: s[k] for k in ('addr', 'name', *fields) if k in s} for s in rows[:top]]
    functions = sorted((f for f in data['functions'] if f.get('alloc_incl') or
                        f.get('freed_incl')),
                       key=lambda f: f['alloc_incl'], reverse=True)[:top]
    return {
        'totals': heap['totals'],
        'heaps': sorted(heap['heaps'], key=lambda h: h['live_bytes'], reverse=True),
        'allocating': ranked('bytes', ('allocs', 'bytes', 'frees', 'freed_bytes',
                                       'leak_count', 'leak_bytes')),
        'holding': ranked('live_bytes', ('live_count', 'live_bytes')),
        'leaking': ranked('leak_bytes', ('leak_count', 'leak_bytes', 'leaks')),
        'functions': [{k: f[k] for k in ('name', 'alloc_calls', 'alloc_bytes', 'alloc_incl',
                                         'free_calls', 'freed_bytes', 'freed_incl')}
                      for f in functions],
    }


def profile_dump_with(run, qmp, output):
    output = Path(output).resolve()
    output.unlink(missing_ok=True)
    was_running = qmp.running()
    profile_send(run, f'dump {output}')
    if not was_running:
        qmp.cont()
    try:
        deadline = time.time() + 30
        while not output.exists():
            if time.time() > deadline:
                raise Failure('profiler did not write the dump within 30 s')
            time.sleep(0.05)
    finally:
        if not was_running:
            qmp.stop()
    data = json.loads(output.read_text())
    if 'heap' in data:
        name_heap_sites(run, data)
    data['summary'] = str(output)
    trace = Path(f'{output}.trace.json')
    if trace.exists():
        data['trace'] = str(trace)
    return data


def default_profile_path(run):
    return run / f'profile-{time.strftime("%H%M%S")}.json'


def profile_control(name, action):
    if action not in ('reset', 'start', 'stop'):
        raise Failure(f'unknown profiler action {action!r}')
    profile_send(run_dir(name), action)
    return {'name': name, 'queued': action}


# Stock 2.0.5 kernel: the task table (Kernel_tasks, KernelTask records), its count, the
# kernel stack the idle task and kernel services run on, and the IRQ dispatcher.
KERNEL_TASKS_2_0_5 = dict(count=0x22008af8, table=0x08a2cbc8, record=0x34, entry=0xc,
                          stack=0x14, stack_bytes=0x18, number=0x20, priority=0x24,
                          thread=0x2c, thread_name=0xc, kernel_stack=(0x08b3afb0, 0x200),
                          irq_entry=0x22003080)


def profile_tasks(name, output=None):
    """Read the guest's task table, write a task file and hand it to the profiler.

    Each task's stack range and name (its thread's name, else task<number>), the kernel
    stack as `kernel` and the IRQ dispatcher as the `irq` entry. The profiler then
    charges instructions to the task whose stack they run on."""
    k = KERNEL_TASKS_2_0_5
    run = run_dir(name)
    with GDB(run) as gdb:
        count, = struct.unpack('<I', gdb.read(k['count'], 4))
        table = gdb.read(k['table'], count * k['record'])
        rows = []
        for i in range(count):
            r = table[i * k['record']:(i + 1) * k['record']]
            stack, size, number, priority, thread = (
                struct.unpack_from('<I', r, k[f])[0]
                for f in ('stack', 'stack_bytes', 'number', 'priority', 'thread'))
            if not stack or not size:
                continue
            label = ''
            if thread:
                label = gdb.read(thread + k['thread_name'], 16).split(b'\0')[0].decode(
                    'latin-1', 'replace').strip()
            rows.append((stack, stack + size, label or f'task{number}', priority))
    lines = [f'{lo:#010x} {hi:#010x} {label}' for lo, hi, label, _ in rows]
    base, size = k['kernel_stack']
    lines.append(f'{base:#010x} {base + size:#010x} kernel')
    lines.append(f'entry {k["irq_entry"]:#010x} irq')
    path = Path(output) if output else run / 'profile.tasks'
    path.write_text(''.join(line + '\n' for line in lines))
    profile_send(run, f'tasks {path}')
    return {'name': name, 'tasks': [dict(stack=f'{lo:#010x}-{hi:#010x}', name=label,
                                         priority=priority) for lo, hi, label, priority in rows],
            'file': str(path)}


def profile_dump(name, output=None):
    run = run_dir(name)
    with QMP(run) as qmp:
        return profile_dump_with(run, qmp, output or default_profile_path(run))


def profile_keys(name, keys, settle=0.0, output=None):
    """Reset the profiler, send keys, let the guest settle, dump."""
    run = run_dir(name)
    with QMP(run) as qmp:
        profile_send(run, 'reset', 'start')
        press(qmp, keys)
        if settle:
            time.sleep(settle)
        data = profile_dump_with(run, qmp, output or default_profile_path(run))
        data['shot'] = str(qmp.shot('profile-' + '-'.join(keys)))
    return data


def instruments(name, template='Time Profiler', seconds=None, keys=(), open_trace=True):
    run = run_dir(name)
    pid = vm_pid(run)
    if pid is None:
        raise Failure(f'{name} is not running')
    trace = run / f'instruments-{time.strftime("%H%M%S")}.trace'
    command = ['xcrun', 'xctrace', 'record', '--template', template,
               '--attach', str(pid), '--output', str(trace)]
    if seconds:
        command += ['--time-limit', f'{seconds}s']
    recorder = subprocess.Popen(command, stdout=sys.stderr)
    try:
        with QMP(run) as qmp:
            if keys:
                time.sleep(3)            # let xctrace attach
                press(qmp, keys)
            else:
                qmp.cont()
            try:
                recorder.wait()
            except KeyboardInterrupt:
                recorder.send_signal(2)
                recorder.wait()
    finally:
        if recorder.poll() is None:
            recorder.terminate()
    if not trace.exists():
        raise Failure('xctrace did not write a trace')
    if open_trace:
        subprocess.run(['open', str(trace)])
    return {'trace': str(trace)}
