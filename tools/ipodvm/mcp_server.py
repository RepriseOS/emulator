#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""MCP server exposing ipodvm as tools (stdio, JSON-RPC 2.0, standard library only).

Register with Claude Code, for example:
    claude mcp add ipodvm -- python3 /path/to/emulator/tools/ipodvm/mcp_server.py

Every tool is a one-shot operation on a VM under /tmp/ipodvm, the same as the
CLI. Progress goes to stderr; stdout carries only protocol messages.
"""
import base64
import json
from pathlib import Path
import sys
import traceback

sys.path.insert(0, str(Path(__file__).resolve().parent))

import core  # noqa: E402
import screen  # noqa: E402

SERVER = {'name': 'ipodvm', 'version': '1.0.0'}
PROTOCOL_VERSIONS = ('2025-06-18', '2025-03-26', '2024-11-05')
NAME = {'type': 'string', 'description': 'VM name (default "vm")'}
KEYS = {'type': 'array', 'items': {'type': 'string'},
        'description': 'ret/select, w/menu, q/up, e/down, a/prev, d/next, s/play'}
REGION = {'type': 'array', 'items': {'type': 'integer'}, 'minItems': 4, 'maxItems': 4,
          'description': 'compare only [x, y, w, h], e.g. the title bar [0, 0, 150, 20]'}
IMAGE = {'type': 'boolean', 'description': 'also return the screenshot image'}
PAUSE = {'type': 'boolean', 'description': 'pause the guest afterwards (default: leave it '
         'running)'}


def tool(name, description, properties=None, required=()):
    return {'name': name, 'description': description,
            'inputSchema': {'type': 'object', 'properties': properties or {},
                            'required': list(required)}}


MIC_SOUND = {'wav': {'type': 'string', 'description': 'WAV file to hear, repeated'},
             'tone': {'type': 'number', 'description': 'test tone in Hz'},
             'silence': {'type': 'boolean'},
             'live': {'type': 'boolean', 'description': 'the Mac\'s microphone; only when the '
                      'user asks for it; needs a VM with a window'},
             'level': {'type': 'number', 'description': 'dB'},
             'beat': {'type': 'number', 'description': 'swell the tone N times per second'},
             'noise': {'type': 'number', 'description': 'noise added at this level, dB'}}

# What a dock and a car ask the iPod.
DOCK_ACTIONS = ('attach', 'detach', 'press', 'now-playing', 'browse', 'play', 'cover', 'send')
DOCK_OPTIONS = {
    'button': {'type': 'string'}, 'hold': {'type': 'number'},
    'category': {'type': 'string', 'description': 'browse: albums, songs, artists, ...'},
    'path': {'type': 'array', 'items': {'type': 'string'}, 'description': 'picks like albums:3'},
    'index': {'type': 'integer'}, 'start': {'type': 'integer'}, 'count': {'type': 'integer'},
    'out': {'type': 'string'}, 'lingo': {'type': 'integer'}, 'command': {'type': 'integer'},
    'data': {'type': 'string', 'description': 'send: hex'},
    'wait': {'type': 'number', 'description': 'send: seconds to listen'}}

TOOLS = [
    tool('vm_launch',
         'Boot a RepriseOS CFW image with the complete feature-test configuration and '
         'return once the first screen is stable (VM left running). Takes 45-75 s. Opens '
         'a live window unless headless. The firmware enters standby after about two '
         'minutes idle only on battery or USB power; any key wakes it. vm_power changes '
         'the power while running. Audio is recorded only with record_audio.',
         {'firmware': {'type': 'string', 'description': 'path to reprise.bin'},
          'disk': {'type': 'string', 'description': 'test disk image (cloned, never modified)'},
          'repo': {'type': 'string', 'description': 'firmware repository (for '
                   'core/apple/native/layout.h and the window title); default: server cwd'},
          'name': NAME, 'headless': {'type': 'boolean'},
          'title': {'type': 'string', 'description': 'window title override'},
          'layout': {'type': 'string', 'description': 'core/apple/native/layout.h override'},
          'flash': {'type': 'string', 'description': 'boot flash image from `ipodvm flash`: '
                    'start through the bootloader with the start-up screens'},
          'loader': {'type': 'string', 'description': 'loader.bin for flash (default: the one '
                     'next to firmware)'},
          'boot_key': {'type': 'string', 'enum': sorted(core.KEY_NAMES),
                       'description': 'hold this key while the iPod starts, with flash'},
          'pause': {'type': 'boolean', 'description': 'pause after boot'},
          'power': {'type': 'string', 'enum': ['adapter', 'usb', 'battery'],
                    'description': 'external power the PMU reports (default adapter: '
                    'idles on the Charging screen and never enters standby)'},
          'persist': {'type': 'boolean', 'description': 'write guest disk changes to the '
                      'run\'s disk clone (no -snapshot); the result reports its path'},
          'record_audio': {'type': 'boolean', 'description': 'record the guest\'s audio to '
                           'the run\'s audio.wav and the headphones, radio included, to '
                           'headphones.wav; the result reports its path'},
          'accessory': {'type': 'array', 'items': {'type': 'string',
                                                   'enum': list(core.ACCESSORIES)},
                        'description': 'plug in before the iPod starts'},
          'battery': {'type': 'integer', 'minimum': 0, 'maximum': 1023,
                      'description': 'raw battery reading (default 844); see vm_battery'},
          'drive': {'type': 'string', 'enum': list(core.DRIVES),
                    'description': 'report a Toshiba hard disk, an iFlash adapter or the '
                    'CE-ATA disk of the thick 2007 iPod and answer at its speed: '
                    'seek, spin-up, transfer rate (default: no rotation rate, host speed)'},
          'cpu': {'type': 'string', 'enum': list(core.CPU),
                  'description': 'ipod: run guest code as fast as an iPod classic, with '
                  'its clock changes and caches modelled (default: host speed)'},
          'cpu_mips': {'type': 'integer', 'minimum': 1, 'maximum': 1000000,
                       'description': 'pace guest code at N million instructions per second'},
          'sysinfo': {'type': 'string', 'description': '0x120-byte SysInfo block the machine '
                      'hands the OS instead of its default (region flags are the word at 0x94)'},
          'elf': {'type': 'string', 'description': 'payload.elf matching firmware, for profiling'},
          'profile': {'type': 'array', 'items': {'type': 'string'},
                      'description': 'payload function globs to profile ([] = all); needs elf'},
          'fn': {'type': 'array', 'items': {'type': 'string'},
                 'description': 'stock functions to profile, "0xADDR:NAME"'},
          'trace': {'type': 'boolean'},
          'timeline': {'type': 'string', 'enum': ['host', 'insns']},
          'signpost': {'type': 'boolean'},
          'heap': {'type': 'array', 'items': {'type': 'string'},
                   'description': 'track heap allocations through hooks "0xADDR:KIND[:NAME]" '
                   '([] = the stock 2.0.5 allocator)'},
          'symbols': {'type': 'string', 'description': 'Ghidra functions.jsonl naming stock '
                      'allocation sites'}},
         ['firmware', 'disk']),
    tool('disk_prepare', 'Clone a test disk and install theme packs from a directory that '
         'mirrors /themes (classic/default.bin, <id>/theme.bin, ...). Removes existing '
         'packs unless keep_themes. Use the new disk with vm_launch.',
         {'base': {'type': 'string'}, 'out': {'type': 'string'},
          'themes': {'type': 'string'}, 'keep_themes': {'type': 'boolean'}},
         ['base', 'out']),
    tool('vm_list', 'List VMs under /tmp/ipodvm with their window titles (owner session).'),
    tool('vm_status', 'Run state, PC/LR, whether the firmware is in standby (asleep), '
         'power, persist, speed, hold and battery settings, and video frames decoded.',
         {'name': NAME}),
    tool('vm_power', 'Plug in or unplug external power on a running VM, as a PMU plug '
         'event: the firmware reacts at once and plugging in wakes it from standby. adapter '
         'idles on the Charging screen; usb or battery leave it and allow standby.',
         {'name': NAME, 'power': {'type': 'string', 'enum': ['adapter', 'usb', 'battery']}},
         ['power']),
    tool('vm_usb', 'USB cable on a running VM. plug: VBUS on, then a host resets and '
         'enumerates the iPod and, unless mount is false, mounts it as macOS does (INQUIRY, '
         'TEST UNIT READY until the iPod hands over the volume, READ CAPACITY, reads), '
         'which brings up the Connected screen (disk mode). charge_only plugs into a '
         'charger: VBUS alone. eject sends a Finder eject (OK to Disconnect, then the '
         'library reloads). unplug pulls the cable. read returns blocks of the data '
         'partition (4096-byte blocks, hex of the first 512 bytes unless out is set); '
         'write puts a file at a block. play sends a tone or a WAV to an iPod with the '
         'USB Audio In extension; plug with mount false first. silence stops it.',
         {'name': NAME,
          'action': {'type': 'string',
                     'enum': ['plug', 'unplug', 'eject', 'status', 'read', 'write', 'play',
                              'silence']},
          'mount': {'type': 'boolean', 'description': 'plug: default true'},
          'charge_only': {'type': 'boolean', 'description': 'plug: VBUS only'},
          'lba': {'type': 'integer', 'minimum': 0},
          'count': {'type': 'integer', 'minimum': 1, 'description': 'read: default 1'},
          'out': {'type': 'string', 'description': 'read: write the blocks to this file'},
          'file': {'type': 'string', 'description': 'write: file to write at lba'},
          'tone': {'type': 'integer', 'description': 'play: Hz, default 1000'},
          'wav': {'type': 'string', 'description': 'play: 16-bit file'},
          'rate': {'type': 'integer', 'enum': [44100, 48000],
                   'description': 'play: of a tone, default 48000'}},
         ['action']),
    tool('vm_serial', 'Serial accessory on the dock connector of a running VM. plug: the '
         'PMU reports an accessory (EXTON3 low, its identify resistor on ADCIN1) '
         'after setting the far end\'s line (rate, format) the UART '
         'model samples against. unplug takes it out. status returns the accessory, its '
         'supply (HCLDO) and the UART as the guest programmed it. Bytes go through the '
         'run\'s serial.sock; serialhost.py wraps it. Line and resistor '
         'settings stay until changed; a VM starts with 57600 8N1 and 500000 ohms.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status']},
          'rate': {'type': 'integer', 'minimum': 300, 'maximum': 3000000,
                   'description': 'far end\'s bit/s'},
          'format': {'type': 'string', 'description': 'far end\'s frame format, e.g. 8N1'},
          'id': {'type': 'integer', 'minimum': 0,
                 'description': 'identify resistor in ohms'}},
         ['action']),
    tool('vm_radio', 'Apple\'s Radio Remote on a running VM (firmware 2.0.5). plug: the main '
         'menu gets a Radio row; the tuner receives made-up stations and plays noise '
         'between them. unplug takes it out. status returns frequency, station and power. '
         'stations replaces the stations. rds changes the RDS name or text of a station '
         'while it plays. press is a button on the remote. tag stores a file about the '
         'playing song on the iPod.',
         {'name': NAME,
          'action': {'type': 'string',
                     'enum': ['plug', 'unplug', 'status', 'stations', 'rds', 'press', 'tag']},
          'tagging': {'type': 'boolean', 'description': 'plug: a radio that can tag songs'},
          'title': {'type': 'string', 'description': 'tag: default the radio text'},
          'artist': {'type': 'string', 'description': 'tag'},
          'stations': {'type': 'string', 'description': 'plug, stations: JSON file with a '
                       'list of {mhz, name, text, signal 0-255, stereo, sound}'},
          'mhz': {'type': 'number', 'description': 'rds: the station (default: tuned one)'},
          'station': {'type': 'string', 'description': 'rds: new name, 8 characters'},
          'text': {'type': 'string', 'description': 'rds: new radio text, 64 characters'},
          'button': {'type': 'string', 'enum': ['play', 'up', 'down', 'next', 'prev']}},
         ['action']),
    tool('vm_mic', 'Microphone on a running VM (firmware 2.0.5): in the dock, or a headset '
         'with a remote. plug: the main menu gets a Voice Memos row. It hears a test tone '
         'unless wav, tone, silence or live is given. sound changes that while it is in. '
         'press is a button on the headset\'s remote. Launch with drive hdd to play a memo '
         'after recording it.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status', 'sound', 'press']},
          'where': {'type': 'string', 'enum': ['dock', 'headset'],
                    'description': 'needed for plug'},
          **MIC_SOUND,
          'button': {'type': 'string', 'enum': list(core.HEADSET_BUTTONS)},
          'count': {'type': 'integer', 'minimum': 1, 'description': 'press: 2 = double click'},
          'hold': {'type': 'number', 'description': 'press: seconds held, default 0.1'}},
         ['action']),
    tool('vm_dock', 'Car kit or dock on the dock connector of a running VM (firmware 2.0.5). '
         'plug: a display shows the attached screen and can browse; a remote has buttons and '
         'track info; a transmitter is told when to transmit. browse lists a category, below '
         'the picks in path. play starts the songs of path at index. cover saves the cover '
         'the iPod sends.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status', *DOCK_ACTIONS]},
          'mode': {'type': 'string', 'enum': list(core.DOCK_MODES)}, **DOCK_OPTIONS},
         ['action']),
    tool('vm_car', "The iPod in a car's USB port, on a running VM. plug: the car tries iAP2, "
         'which needs the iAP2 Accessories extension, and goes on with iAP1; protocol picks '
         "one. The iPod's digital audio goes to usb-audio.wav; status names the file. The other "
         'actions are those of vm_dock. With iAP2 only press and now-playing work.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status', *DOCK_ACTIONS]},
          'protocol': {'type': 'string', 'enum': list(core.CAR_PROTOCOLS)},
          **DOCK_OPTIONS}, ['action']),
    tool('vm_speakers', 'Speaker dock with tone presets on a running VM. plug: the main menu gets a '
         'Speakers row with Tone Control. status names the preset the iPod chose.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status']},
          'presets': {'type': 'array', 'items': {'type': 'string'},
                      'description': 'plug: names of its presets'}}, ['action']),
    tool('vm_headphones', 'Plain headphones on a running VM. VMs start with them in. unplug '
         'leaves the jack empty, plug puts them back. A headset is vm_mic.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status']}}, ['action']),
    tool('vm_tv', 'TV cable on the dock connector of a running VM. plug: returns once '
         'the iPod has accepted the cable; TV out starts with a video or slideshow '
         'when its TV Out setting is On, and a TV window opens unless the VM is headless. '
         'unplug takes it out. status returns cable, signal and layers. screenshot with tv '
         'returns the picture.',
         {'name': NAME,
          'action': {'type': 'string', 'enum': ['plug', 'unplug', 'status']},
          'type': {'type': 'string', 'enum': list(core.TV_SIGNALS),
                   'description': 'plug: default composite'}},
         ['action']),
    tool('vm_hold', 'Move the Hold switch on a running VM, as a PMU hold event: the '
         'firmware re-reads the switch at once. true locks (wheel and button input is '
         'dropped), false unlocks. VMs start unlocked.',
         {'name': NAME, 'hold': {'type': 'boolean'}}, ['hold']),
    tool('vm_battery', 'Set the raw battery reading (0-1023) the PMU\'s A/D converter '
         'returns on a running VM (default 844). On battery power the firmware follows '
         'it within a minute or two: 400 shows a red battery; 0 shows the Low Battery '
         'screen and powers off. Lower it while the VM is awake: in standby or on a '
         'wake at 0 it powers off without the screen.',
         {'name': NAME, 'raw': {'type': 'integer', 'minimum': 0, 'maximum': 1023}},
         ['raw']),
    tool('vm_speed', 'Fast-forward guest time on a running VM: the timer block (kernel '
         'tick, microsecond counter) runs `factor` times faster, so timeouts such as the '
         'two-minute standby pass sooner. Device timers (wheel, LCD, audio, ATA) and the '
         'RTC keep real time, so set 1 again before input or audio checks.',
         {'name': NAME, 'factor': {'type': 'integer', 'minimum': 1,
                                   'maximum': core.MAX_SPEED,
                                   'description': '1 = real time'}},
         ['factor']),
    tool('vm_quit', 'Stop a VM.', {'name': NAME}),
    tool('vm_run', 'Resume the guest, for `seconds` then pause if given (slow screens and '
         'disk loads need real guest time; a paused guest gets none).',
         {'name': NAME, 'seconds': {'type': 'number'},
          'speed': {'type': 'integer', 'minimum': 1, 'maximum': core.MAX_SPEED,
                    'description': 'guest speed for the seconds, restored afterwards'}}),
    tool('vm_pause', 'Pause the guest.', {'name': NAME}),
    tool('vm_prune', 'Delete stopped run directories under /tmp/ipodvm: the named ones, or '
         'those launched more than `days` ago. Running VMs are kept. Reports the APFS '
         'space each run holds on its own (disk clones share the rest).',
         {'names': {'type': 'array', 'items': {'type': 'string'}},
          'days': {'type': 'number', 'description': 'default 7'},
          'dry_run': {'type': 'boolean'}}),
    tool('screen', 'Read the screen as JSON: title, rows (label, value, detail), '
         'selected row, preview pane text, state (list/other/charging/blank/panic); asleep '
         'when the firmware is in standby (the last frame stays on screen).',
         {'name': NAME, 'image': IMAGE}),
    tool('goto', 'Navigate by row labels, e.g. "Settings/Theme": returns to the main menu '
         '(passing Language and the Charging screen), scrolls to each row, selects it. '
         'Returns the steps and the final screen. Selecting a toggle row toggles it.',
         {'name': NAME, 'path': {'type': 'string'},
          'from_root': {'type': 'boolean', 'description': 'default true; false starts here'},
          'image': IMAGE},
         ['path']),
    tool('press', 'Resume and send keys, each waiting until the screen settles. Reports '
         'whether the frame changed and woke=true if the guest was in standby (the waking key is also '
         'delivered). Prefer select/menu for buttons and goto for navigation.',
         {'name': NAME, 'keys': KEYS, 'image': IMAGE, 'pause': PAUSE}, ['keys']),
    tool('select', 'Press Select and verify the screen changed outside areas that animate on their own '
         '(marquees, captions; listed in `animated`), retrying safely if dropped.',
         {'name': NAME, 'region': REGION, 'image': IMAGE, 'pause': PAUSE}),
    tool('menu', 'Press Menu and verify the screen changed outside areas that animate on their own '
         '(marquees, captions; listed in `animated`), retrying safely if dropped.',
         {'name': NAME, 'region': REGION, 'image': IMAGE, 'pause': PAUSE}),
    tool('screenshot', 'Return the current screen as an image.',
         {'name': NAME, 'tv': {'type': 'boolean',
                               'description': 'the TV picture instead of the LCD'}}),
    tool('wait', 'Run the guest until the screen changes, two polls match, or the '
         'firmware is in standby (asleep). `speed` applies for the wait and is restored '
         f'afterwards; asleep defaults to {core.ASLEEP_SPEED}.',
         {'name': NAME, 'until': {'type': 'string', 'enum': ['change', 'stable', 'asleep']},
          'timeout': {'type': 'number'}, 'image': IMAGE, 'pause': PAUSE,
          'speed': {'type': 'integer', 'minimum': 1, 'maximum': core.MAX_SPEED}}),
    tool('profile_keys', 'Reset the profiler, send keys, dump: per-function calls and guest '
         'instruction counts and, with heap hooks, the heap allocated, held and leaked by '
         'that input (VM must be launched with profiling).',
         {'name': NAME, 'keys': KEYS, 'settle': {'type': 'number'},
          'top': {'type': 'integer', 'description': 'functions and heap sites to return (default 25)'}},
         ['keys']),
    tool('profile_dump', 'Dump the profiler totals since the last reset (heap: current live '
         'totals plus window statistics).',
         {'name': NAME, 'top': {'type': 'integer'}}),
    tool('profile_control', 'Queue a profiler reset, start or stop.',
         {'name': NAME, 'action': {'type': 'string', 'enum': ['reset', 'start', 'stop']}},
         ['action']),
    tool('hmp', 'Run a raw QEMU HMP command, e.g. "info registers".',
         {'name': NAME, 'command': {'type': 'string'}}, ['command']),
    tool('mem_read', 'Read guest memory over the GDB stub (pauses the guest).',
         {'name': NAME, 'address': {'type': 'string', 'description': 'e.g. "0x081215d8"'},
          'length': {'type': 'integer', 'description': 'bytes (default 64)'}}, ['address']),
    tool('mem_write', 'Write guest memory, e.g. a live code patch (pauses the guest). Returns '
         'the replaced bytes; write them back to undo.',
         {'name': NAME, 'address': {'type': 'string'},
          'hex': {'type': 'string', 'description': 'bytes, e.g. "1eff2fe1" (ARM bx lr)'},
          'words': {'type': 'array', 'items': {'type': 'string'},
                    'description': '32-bit little-endian words instead of hex, e.g. '
                    '["0xe12fff1e"]'}},
         ['address']),
    tool('debug_break', 'Run until a breakpoint or watchpoint hits and return registers, '
         'stack and requested memory at each hit, plus a screenshot. Points last only for '
         'this call; the guest is left paused, also on a timeout.',
         {'name': NAME,
          'points': {'type': 'array', 'items': {'type': 'string'},
                     'description': '"0xADDR" (odd = Thumb), "hw:0xADDR", or watchpoints '
                     '"w:0xADDR[:LEN]" (write), "r:..." (read), "a:..." (access)'},
          'keys': KEYS, 'timeout': {'type': 'number', 'description': 'seconds (default 60)'},
          'hits': {'type': 'integer', 'description': 'hits to collect (default 1)'},
          'dump': {'type': 'array', 'items': {'type': 'string'},
                   'description': 'memory to read at each hit, "0xADDR:LEN" or "r0:LEN"'},
          'stack': {'type': 'integer', 'description': 'bytes from SP per hit (default 64)'},
          'image': IMAGE},
         ['points']),
    tool('debug_step', 'Single-step the paused guest; returns each PC and the final registers.',
         {'name': NAME, 'count': {'type': 'integer'}}),
    tool('reg_write', 'Set a register of the paused guest (r0-r15, sp, lr, pc, cpsr).',
         {'name': NAME, 'register': {'type': 'string'}, 'value': {'type': 'string'}},
         ['register', 'value']),
]


def trim_profile(data, top):
    data = dict(data)
    if 'heap' in data:
        data['heap'] = core.heap_views(data, top or 25)
    data['functions'] = data['functions'][:top or 25]
    return data


def call(name, a):
    vm = a.get('name', 'vm')
    if name == 'vm_launch':
        repo = Path(a.get('repo') or Path.cwd()).expanduser()

        def path(key):      # relative paths are relative to the firmware repository
            return str(repo / a[key]) if a.get(key) else None
        return core.launch(vm, path('firmware'), path('disk'), layout=path('layout'),
                           title=a.get('title'), headless=a.get('headless', False),
                           pause=a.get('pause', False), elf=path('elf'),
                           profile=a.get('profile'), fns=a.get('fn'),
                           trace=a.get('trace', False), timeline=a.get('timeline'),
                           signpost=a.get('signpost', False), heap=a.get('heap'),
                           symbols=path('symbols'), cwd=str(repo),
                           power=a.get('power', 'adapter'), persist=a.get('persist', False),
                           battery=a.get('battery'),
                           record_audio=a.get('record_audio', False),
                           sysinfo=path('sysinfo'), drive=a.get('drive'),
                           cpu=a.get('cpu'), cpu_mips=a.get('cpu_mips'),
                           accessory=a.get('accessory'), flash=path('flash'),
                           loader=path('loader'), boot_key=a.get('boot_key'))
    if name == 'disk_prepare':
        return core.prepare_disk(a['base'], a['out'], a.get('themes'),
                                 not a.get('keep_themes', False))
    if name == 'vm_list':
        return core.list_vms()
    if name == 'vm_status':
        return core.status(vm)
    if name == 'vm_power':
        return core.set_power(vm, a['power'])
    if name == 'vm_usb':
        action = a['action']
        if action == 'plug':
            return core.usb_plug(vm, a.get('mount', True), a.get('charge_only', False))
        if action == 'unplug':
            return core.usb_unplug(vm)
        if action == 'eject':
            return core.usb_eject(vm)
        if action == 'status':
            return core.usb_status(vm)
        if action == 'read':
            return core.usb_read(vm, a['lba'], a.get('count', 1), a.get('out'))
        if action == 'play':
            return core.usb_play(vm, a.get('tone'), a.get('wav'), a.get('rate'))
        if action == 'silence':
            return core.usb_silence(vm)
        return core.usb_write(vm, a['lba'], a['file'])
    if name == 'vm_serial':
        action = a['action']
        if action == 'plug':
            return core.serial_plug(vm, a.get('rate'), a.get('format'), a.get('id'))
        if action == 'unplug':
            return core.serial_unplug(vm)
        return core.serial_status(vm, a.get('rate'), a.get('format'), a.get('id'))
    if name == 'vm_radio':
        action = a['action']
        if action == 'plug':
            return core.radio_plug(vm, a.get('stations'), tagging=a.get('tagging', False))
        if action == 'tag':
            return core.accessory_request(vm, 'radio', cmd='tag', title=a.get('title'),
                                          artist=a.get('artist'))
        if action == 'unplug':
            return core.accessory_unplug(vm, 'radio')
        if action == 'stations':
            return core.accessory_request(vm, 'radio', cmd='stations',
                                          stations=core.load_station_file(a['stations']))
        if action == 'rds':
            return core.accessory_request(vm, 'radio', cmd='rds', mhz=a.get('mhz'),
                                          station=a.get('station'), text=a.get('text'))
        if action == 'press':
            return core.accessory_request(vm, 'radio', cmd='press', button=a['button'])
        return core.accessory_request(vm, 'radio')
    if name == 'vm_mic':
        action = a['action']
        spec = core.sound_spec(*(a.get(key) for key in MIC_SOUND))
        if action == 'plug':
            return core.mic_plug(vm, a['where'], spec)
        if action == 'unplug':
            return core.mic_unplug(vm, a.get('where'))
        if action == 'sound':
            return core.mic_sound(vm, spec, a.get('where'))
        if action == 'press':
            return core.mic_press(vm, a['button'], a.get('count', 1),
                                  a.get('hold', core.HEADSET_CLICK))
        return core.mic_status(vm)
    if name in ('vm_dock', 'vm_car'):
        action, kind = a['action'], name[3:]
        if action == 'plug':
            return (core.dock_plug(vm, a.get('mode', 'display')) if kind == 'dock' else
                    core.car_plug(vm, a.get('protocol')))
        if action == 'unplug':
            return core.accessory_unplug(vm, 'dock') if kind == 'dock' else core.car_unplug(vm)
        if action == 'cover':
            return core.dock_cover(vm, a.get('out'), kind)
        request = {key: a[key] for key in ('button', 'hold', 'category', 'start', 'count',
                                           'lingo', 'command', 'data', 'wait') if key in a}
        if action in ('browse', 'play'):
            request['path'] = core.dock_path(a.get('path'))
        if action == 'play':
            action, request['play'] = 'browse', a['index']
        return core.accessory_request(vm, kind, cmd=action, **request)
    if name == 'vm_speakers':
        if a['action'] == 'plug':
            return core.accessory_plug(vm, 'speakers', presets=a.get('presets'))
        if a['action'] == 'unplug':
            return core.accessory_unplug(vm, 'speakers')
        return core.accessory_request(vm, 'speakers')
    if name == 'vm_headphones':
        if a['action'] == 'status':
            return core.headphones_status(vm)
        return core.set_headphones(vm, a['action'] == 'plug')
    if name == 'vm_tv':
        if a['action'] == 'plug':
            return core.tv_plug(vm, a.get('type', 'composite'))
        if a['action'] == 'unplug':
            return core.tv_unplug(vm)
        return core.tv_status(vm)
    if name == 'vm_hold':
        return core.set_hold(vm, a['hold'])
    if name == 'vm_battery':
        return core.set_battery(vm, a['raw'])
    if name == 'vm_speed':
        return core.set_speed(vm, a['factor'])
    if name == 'vm_quit':
        return core.quit_vm(vm)
    if name == 'vm_run':
        return core.resume(vm, a.get('seconds'), a.get('speed'))
    if name == 'vm_prune':
        return core.prune(a.get('days', 7), a.get('names'), a.get('dry_run', False))
    if name == 'vm_pause':
        return core.pause(vm)
    if name == 'screen':
        return screen.screen(vm)
    if name == 'goto':
        return screen.goto(vm, a['path'], a.get('from_root', True))
    if name == 'press':
        return core.key(vm, a['keys'], a.get('pause', False))
    if name in ('select', 'menu'):
        region = tuple(a['region']) if a.get('region') else None
        return core.button(vm, name, region, pause=a.get('pause', False))
    if name == 'screenshot':
        return core.screenshot(vm, tv=a.get('tv', False))
    if name == 'wait':
        return core.wait(vm, a.get('until', 'stable'), a.get('timeout', 60),
                         pause=a.get('pause', False), speed=a.get('speed'))
    if name == 'profile_keys':
        return trim_profile(core.profile_keys(vm, a['keys'], a.get('settle', 0)), a.get('top'))
    if name == 'profile_dump':
        return trim_profile(core.profile_dump(vm), a.get('top'))
    if name == 'profile_control':
        return core.profile_control(vm, a['action'])
    if name == 'hmp':
        return core.hmp(vm, a['command'])
    if name == 'mem_read':
        return core.peek(vm, a['address'], a.get('length', 64))
    if name == 'mem_write':
        if bool(a.get('hex')) == bool(a.get('words')):
            raise core.Failure('mem_write takes either hex or words')
        data = core.poke_bytes(a['words'], words=True) if a.get('words') else \
            core.poke_bytes([a['hex']])
        return core.poke(vm, a['address'], data)
    if name == 'debug_break':
        return core.debug_break(vm, a['points'], a.get('keys'), a.get('timeout', 60),
                                a.get('dump'), a.get('stack', 64), a.get('hits', 1))
    if name == 'debug_step':
        return core.step(vm, a.get('count', 1))
    if name == 'reg_write':
        return core.set_register(vm, a['register'], a['value'])
    raise core.Failure(f'unknown tool {name}')


def tool_result(name, arguments):
    try:
        data = call(name, arguments)
    except core.Failure as error:
        return {'content': [{'type': 'text', 'text': str(error)}], 'isError': True}
    except Exception:
        return {'content': [{'type': 'text', 'text': traceback.format_exc()}], 'isError': True}
    content = [{'type': 'text', 'text': data if isinstance(data, str) else json.dumps(data, indent=1)}]
    shot = data.get('shot') if isinstance(data, dict) else None
    if shot and (name == 'screenshot' or arguments.get('image')):
        content.append({'type': 'image', 'mimeType': 'image/png',
                        'data': base64.b64encode(Path(shot).read_bytes()).decode()})
    return {'content': content}


def handle(message):
    method, ident = message.get('method'), message.get('id')
    params = message.get('params') or {}
    if method == 'initialize':
        requested = params.get('protocolVersion')
        version = requested if requested in PROTOCOL_VERSIONS else PROTOCOL_VERSIONS[0]
        result = {'protocolVersion': version,
                  'capabilities': {'tools': {}}, 'serverInfo': SERVER}
    elif method == 'tools/list':
        result = {'tools': TOOLS}
    elif method == 'tools/call':
        result = tool_result(params['name'], params.get('arguments') or {})
    elif method == 'ping':
        result = {}
    elif ident is None:
        return None                      # notification
    else:
        return {'jsonrpc': '2.0', 'id': ident,
                'error': {'code': -32601, 'message': f'unknown method {method}'}}
    return {'jsonrpc': '2.0', 'id': ident, 'result': result}


def main():
    for line in sys.stdin:
        if not line.strip():
            continue
        try:
            message = json.loads(line)
        except ValueError as error:
            reply = {'jsonrpc': '2.0', 'id': None,
                     'error': {'code': -32700, 'message': str(error)}}
        else:
            try:
                reply = handle(message)
            except (KeyError, TypeError) as error:
                reply = {'jsonrpc': '2.0', 'id': message.get('id'),
                         'error': {'code': -32602, 'message': f'invalid params: {error}'}}
            except Exception as error:
                reply = {'jsonrpc': '2.0', 'id': message.get('id'),
                         'error': {'code': -32603, 'message': str(error)}}
        if reply is not None:
            sys.stdout.write(json.dumps(reply) + '\n')
            sys.stdout.flush()


if __name__ == '__main__':
    main()
