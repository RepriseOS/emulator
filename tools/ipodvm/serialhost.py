"""Serial accessory for the emulated iPod: the far end of the dock connector.

The machine's UART model (hw/arm/ipod_classic/ipod_classic_uart.c) carries
port 0, the dock serial line, over the run's serial.sock. A socket carries
bytes without a rate, so the far end states its rate and format over QMP
(the machine's serial-rate and serial-format properties). The model paces
and samples every byte against what the guest programmed. The PMU model
reports the accessory itself: EXTON3 and the identify resistor.

    from serialhost import Accessory
    with Accessory('/tmp/ipodvm/vm', rate=19200) as acc:
        acc.plug()
        acc.send(bytes.fromhex('ff55020000fe'))
        print(acc.receive(timeout=2.0).hex())

CLI:  python3 serialhost.py <run> status
      python3 serialhost.py <run> send HEX [--rate N] [--format 8N1] [--wait S]
      python3 serialhost.py <run> listen [--seconds S]
"""

import argparse
import json
from pathlib import Path
import socket
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import core  # noqa: E402


class SerialError(Exception):
    pass


class Accessory:
    """One connection to the dock serial line, plus its QMP side channel."""

    def __init__(self, run, rate=None, fmt=None, ohms=None, connect_timeout=5.0):
        """Connect; set the far end's rate and format only where given."""
        self.run = Path(run)
        self.ohms = ohms
        path = self.run / 'serial.sock'
        if not path.exists():
            raise SerialError(f'{path} missing; launch the VM with this ipodvm')
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        deadline = time.time() + connect_timeout
        while True:
            try:
                self.sock.connect(str(path))
                break
            except OSError as error:
                if time.time() > deadline:
                    raise SerialError(f'cannot connect to {path}: {error}')
                time.sleep(0.1)
        self.sock.settimeout(0.05)
        try:
            state = self.set_line(rate, fmt)
        except BaseException:
            self.sock.close()
            raise
        self.rate, self.fmt = state['host_rate'], state['host_format']

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        self.sock.close()

    def _qmp(self, **settings):
        return run_state(self.run, **settings)

    def set_line(self, rate=None, fmt=None):
        """Change the far end's rate and format; takes effect with the next byte."""
        state = self._qmp(rate=rate, fmt=fmt)
        self.rate, self.fmt = state['host_rate'], state['host_format']
        return state

    def plug(self, ohms=None):
        """Accessory in: EXTON3 falls and ADCIN1 reads the identify resistor."""
        if ohms is not None:
            self.ohms = ohms
        return self._qmp(ohms=self.ohms, present=True)

    def unplug(self):
        return self._qmp(present=False)

    def status(self):
        return self._qmp()

    def send(self, data):
        """Queue bytes on the line; the model takes them at the line rate.

        The model queues 4096 bytes, so a longer burst blocks until the line
        has carried the rest."""
        data = bytes(data)
        self.sock.settimeout(5.0 + len(data) * 12 / self.rate)
        try:
            self.sock.sendall(data)
        finally:
            self.sock.settimeout(0.05)

    def send_paced(self, data):
        """Send and wait for the bytes to clear the line at the far end's rate."""
        self.send(data)
        bits = 1 + int(self.fmt[0]) + (self.fmt[1] != 'N') + int(self.fmt[2])
        time.sleep(len(data) * bits / self.rate)

    def receive(self, timeout=1.0, idle=0.2, limit=None):
        """Bytes from the iPod until `idle` s of silence or `timeout` s in all."""
        data = bytearray()
        end = time.time() + timeout
        last = time.time()
        while time.time() < end and (limit is None or len(data) < limit):
            try:
                chunk = self.sock.recv(4096)
            except (TimeoutError, socket.timeout):
                if data and time.time() - last >= idle:
                    break
                continue
            if not chunk:
                raise SerialError('serial.sock closed (VM gone?)')
            data += chunk
            last = time.time()
        return bytes(data)

    def drain(self):
        """Discard anything already received."""
        return self.receive(timeout=0.1, idle=0.05)


def run_state(run, **settings):
    """Apply `settings` (core.serial_configure) and return the serial state of a run."""
    with core.QMP(Path(run)) as qmp:
        core.serial_configure(qmp, **settings)
        return core.serial_state(qmp)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('run', help='run directory, e.g. /tmp/ipodvm/vm')
    parser.add_argument('command', choices=['status', 'send', 'listen'])
    parser.add_argument('hex', nargs='?', help='send: bytes as hex')
    parser.add_argument('--rate', type=int, help='far end\'s bit/s (default: unchanged)')
    parser.add_argument('--format', help='far end\'s frame format (default: unchanged)')
    parser.add_argument('--wait', type=float, default=2.0, help='send: seconds to listen')
    parser.add_argument('--seconds', type=float, default=10.0, help='listen: seconds')
    a = parser.parse_args()
    if a.command == 'status':
        print(json.dumps(run_state(a.run, rate=a.rate, fmt=a.format), indent=2))
        return
    with Accessory(a.run, a.rate, a.format) as acc:
        if a.command == 'send':
            acc.send(bytes.fromhex(a.hex or ''))
            reply = acc.receive(timeout=a.wait)
        else:
            reply = acc.receive(timeout=a.seconds, idle=a.seconds)
    print(reply.hex(' ') if reply else '(nothing)')


if __name__ == '__main__':
    try:
        main()
    except (SerialError, core.Failure) as error:
        sys.exit(f'serialhost: {error}')
