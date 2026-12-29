#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Launch, drive, read, navigate and profile emulated iPod classic VMs.

`launch` boots a RepriseOS CFW image (body plus appended payload); the other
commands work with whatever firmware the VM runs. Each VM lives in
/tmp/ipodvm/<name>/. Every command is a one-shot QMP client; there is no
interactive control shell. Add --json for machine-readable output.
See README.md next to this file.
"""
import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import core  # noqa: E402
import screen  # noqa: E402


def show_screen(data):
    title = data.get('title') or '(no title)'
    print(f'{title}  [{data["state"]}]')
    for row in data.get('rows', []):
        mark = '>' if row.get('selected') else ' '
        text = row['label']
        if row.get('value'):
            text += f' = {row["value"]}'
        if row.get('detail'):
            text += f'  ({row["detail"]})'
        print(f' {mark} {text}')
    if data.get('text'):
        print('  ' + ' | '.join(data['text']))
    if data.get('preview'):
        print(f'  preview: {" | ".join(data["preview"])}')
    if data.get('asleep'):
        print('  asleep: the firmware is in standby; any key wakes it')
    print(f'  shot: {data["shot"]}')


def show_heap(data, top):
    views = core.heap_views(data, top)
    t = views['totals']
    print(f'heap: {t["live_bytes"]:,} B live in {t["live_count"]:,} blocks; since reset '
          f'{t["allocs"]:,} allocs {t["bytes"]:,} B, {t["frees"]:,} frees '
          f'{t["freed_bytes"]:,} B, peak {t["peak_bytes"]:,} B live')
    problems = [f'{t[k]:,} {k.replace("_", " ")}' for k in
                ('failed', 'untracked_frees', 'replaced', 'dropped') if t[k]]
    if problems:
        print(f'  warning: {", ".join(problems)}')
    for h in views['heaps']:
        print(f'  heap {h["heap"]}: {h["live_bytes"]:>12,} B live {h["live_count"]:>8,} blocks'
              f'  peak {h["peak_bytes"]:>12,}  +{h["bytes"]:,} -{h["freed_bytes"]:,}')

    def site_label(s):
        return f'{s["addr"]} {s.get("name") or ""}'[:48]
    tables = [('allocating since reset', 'allocating', ('allocs', 'bytes', 'leak_bytes')),
              ('holding live bytes', 'holding', ('live_count', 'live_bytes')),
              ('leaked since reset', 'leaking', ('leak_count', 'leak_bytes'))]
    for title, key, columns in tables:
        if not views[key]:
            continue
        print(f'{"site (" + title + ")":48} ' + ' '.join(f'{c:>12}' for c in columns))
        for s in views[key]:
            print(f'{site_label(s):48} ' + ' '.join(f'{s[c]:>12,}' for c in columns))
    if views['functions']:
        columns = ('alloc_calls', 'alloc_bytes', 'alloc_incl', 'freed_bytes', 'freed_incl')
        print(f'{"function (heap)":36} ' + ' '.join(f'{c:>12}' for c in columns))
        for f in views['functions']:
            print(f'{f["name"][:36]:36} ' + ' '.join(f'{f[c]:>12,}' for c in columns))
    print('bytes are requested sizes; allocator headers and rounding are not included')


def show_profile(data, top, heap_only=False):
    if heap_only:
        if 'heap' not in data:
            raise core.Failure('this VM was launched without heap hooks (--heap)')
        show_heap(data, top)
        print(f'summary {data["summary"]}')
        return
    total = data['insns'] or 1
    print(f'{data["insns"]:,} guest instructions recorded over '
          f'{data["host_ns"] / 1e9:.1f} s host time')
    print(f'{"function":36} {"calls":>8} {"incl insns":>14} {"%":>6} {"self insns":>14} '
          f'{"avg":>11} {"max":>11} {"host ms":>9}')
    for f in data['functions'][:top]:
        avg = f['incl'] // f['calls'] if f['calls'] else 0
        note = f'  ({f["unclosed"]} unclosed)' if f['unclosed'] else ''
        print(f'{f["name"][:36]:36} {f["calls"]:>8,} {f["incl"]:>14,} '
              f'{100 * f["incl"] / total:>5.1f}% {f["self"]:>14,} {avg:>11,} '
              f'{f["max"]:>11,} {f["host_ns"] / 1e6:>9.1f}{note}')
    print('incl counts watched and unwatched callees; self excludes watched callees only, '
          'so stock code a hook calls is part of its self')
    if data.get('tasks'):
        print(f'{"task":36} {"stack":>21} {"insns":>14} {"%":>6} {"switches":>9}')
        for t in data['tasks'][:top]:
            print(f'{t["name"][:36]:36} {t["stack"]:>21} {t["insns"]:>14,} '
                  f'{100 * t["insns"] / total:>5.1f}% {t["switches"]:>9,}')
    if 'heap' in data:
        show_heap(data, top)
    if data.get('events_dropped'):
        print(f'warning: {data["events_dropped"]:,} trace events dropped (tracecap)')
    print(f'summary {data["summary"]}')
    if data.get('trace'):
        print(f'trace   {data["trace"]}  (open in https://ui.perfetto.dev)')
    if data.get('shot'):
        print(f'shot    {data["shot"]}')


def show_state(state):
    regs = state['registers']
    names = [f'r{i}' for i in range(13)] + ['sp', 'lr', 'pc', 'cpsr']
    for row in range(0, len(names), 4):
        print('  ' + '  '.join(f'{n:>4}={regs[n]}' for n in names[row:row + 4]))
    for base, lines in state.get('memory', {}).items():
        print(f'  memory at {base}:')
        for line in lines:
            print(f'    {line}')


def show_debug(data):
    if 'pcs' in data:
        print('stepped: ' + ' '.join(data['pcs']))
        show_state(data)
        return
    for number, hit in enumerate(data['hits'], 1):
        watch = f' (access at {hit["watch"]})' if hit.get('watch') else ''
        print(f'hit {number}: {hit["point"] or "unknown point"}{watch}')
        show_state(hit)
    if not data['hit']:
        print(f'no hit ({", ".join(data["points"])}); paused at PC={data["pc"]} LR={data["lr"]}')
    print(f'shot    {data["shot"]}')


def show_radio(data):
    if not data.get('accessory'):
        print(f'{data["name"]}: radio out')
        return
    print(f'{data["name"]}: radio in, {data["state"]}')
    if data.get('error'):
        print(f'  error    {data["error"]}')
    station = data['station']
    print(f'  tuner    {"on" if data["power"] else "off"}, {data["mhz"]:g} MHz, '
          f'signal {data["signal"]}')
    if station:
        print(f'  station  {station["name"]}  {station["text"]}  [{station["sound"]}]')
    print(f'  stations {", ".join(f"{mhz:g}" for mhz in data["stations"]) or "none"}')
    if data.get('tags') is not None:
        print(f'  tags     {data["tags"]}' +
              (f', last {data["tagged"]}' if data.get('tagged') else ''))


def show_speakers(data):
    if not data.get('accessory'):
        print(f'{data["name"]}: no speakers')
        return
    print(f'{data["name"]}: speakers in, {data["state"]}')
    if data.get('error'):
        print(f'  error    {data["error"]}')
    print(f'  preset   {data["preset"]}\n  presets  {", ".join(data["presets"]) or "none"}')


def show_dock(data):
    if 'now_playing' in data:
        playing = data['now_playing']
        print(f'{data["name"]}: {playing["state"]}')
        if 'title' in playing:
            print(f'  {playing["title"]} / {playing["artist"]} / {playing["album"]}\n'
                  f'  track    {playing.get("index", "")}  at {playing["position_ms"] / 1000:.1f} of '
                  f'{playing["length_ms"] / 1000:.1f} s')
        volume = ('' if 'volume' not in playing else 'volume   muted  ' if playing['muted'] else
                  f'volume   {playing["volume"]}  ')
        print(f'  {volume}shuffle {playing["shuffle"]}  repeat {playing["repeat"]}')
    elif 'records' in data:
        print(f'{data["name"]}: {data["total"]} {data["category"]}')
        for record in data['records']:
            print(f'  {record["index"]:5}  {record["name"]}')
    elif 'cover' in data:
        print(f'{data["cover"]}  {data["width"]} x {data["height"]}')
    elif 'replies' in data:
        for reply in data['replies']:
            print(f'{reply["lingo"]:02x} {reply["command"]:02x} {reply["data"]}')
    elif not data.get('accessory'):
        print(f'{data["name"]}: {"no dock" if "power" not in data else "no car"}')
    else:
        extra = ''
        if 'attached' in data:
            extra = ', attached' if data['attached'] else ', not attached'
        if 'transmitting' in data:
            extra = {True: ', on', False: ', off', None: ', not told yet'}[data['transmitting']]
        what = 'car' if data['accessory'] == 'car' else f'{data["mode"]} dock'
        if data.get('protocol'):
            what += f' ({data["protocol"].replace("iap", "iAP")})'
        print(f'{data["name"]}: {what} in, {data["state"]}{extra}')
        audio = data.get('audio')
        if audio and audio['file']:
            rate = f'{audio["rate"]} Hz' if audio['rate'] else 'off'
            print(f'  audio    {rate}, {audio["frames"]} frames in {audio["packets"]} packets\n'
                  f'           {audio["file"]}')
        if data.get('error'):
            print(f'  error    {data["error"]}')


def show_mic(data):
    if 'button' in data:
        print(f'{data["name"]}: {data["button"]} pressed'
              + (f' {data["count"]} times' if data['count'] > 1 else ''))
        return
    dock, headset = data['dock'], data['headset']
    if not dock and not headset:
        print(f'{data["name"]}: no microphone')
    if dock:
        print(f'{data["name"]}: dock microphone in, {dock["state"]}, {dock["mode"]}  '
              f'[{dock["sound"]}]')
        if dock.get('error'):
            print(f'  error    {dock["error"]}')
    if headset:
        print(f'{data["name"]}: headset in  [{headset["sound"]}]')
    if any(part and part['sound'].startswith('live') for part in (dock, headset)):
        print("  The Mac's microphone is on. `mic unplug` or another sound turns it off.")


def show(command, data, args):
    if args.json:
        print(json.dumps(data, indent=2))
    elif command in ('screen',):
        show_screen(data)
    elif command == 'goto':
        for step in data['steps']:
            print(f'  {step}')
        show_screen(data)
    elif command == 'profile' and 'tasks' in data and 'functions' not in data:
        for t in data['tasks']:
            print(f'  {t["stack"]}  {t["name"]}  priority {t["priority"]:#x}')
        print(f'tasks   {data["file"]}')
    elif command == 'profile' and 'functions' in data:
        show_profile(data, args.top, args.action == 'heap')
    elif command == 'list':
        for vm in data:
            state = f'running pid {vm["pid"]}' if vm['running'] else 'stopped'
            print(f'{vm["name"]:16} {state:18} {vm["title"]}')
    elif command == 'prune':
        for run in data['removed']:
            print(f'{run["name"]:16} {run["private"] / 2**20:8.1f} MiB own '
                  f'({run["allocated"] / 2**20:.1f} MiB with shared clone blocks)')
        for name in data['running_kept']:
            print(f'{name:16} running, kept')
        print(f'{"would free" if data["dry_run"] else "freed"} '
              f'{data["private_bytes"] / 2**20:.1f} MiB')
    elif command == 'hmp':
        print(data, end='')
    elif command == 'peek':
        print('\n'.join(data['words']) or data['hex'])
    elif command in ('break', 'step'):
        show_debug(data)
    elif command == 'status':
        print(f'{data["name"]}: {data["state"]}{" (asleep)" if data["asleep"] else ""}  '
              f'pid {data["pid"]}  PC={data["pc"]} LR={data["lr"]}')
        print(f'  title    {data["title"]}')
        print(f'  firmware {data["firmware"]["path"]} ({data["firmware"]["sha256"][:12]})')
        if data.get('profile'):
            print(f'  profiling {data["profile"]["functions"]} functions, '
                  f'{data["profile"].get("heap_hooks", 0)} heap hooks')
        print(f'  power    {data["power"]}'
              + ('  persist (guest writes reach the run\'s disk.img)' if data['persist'] else ''))
        print(f'  speed    {data["speed"]}x')
        print(f'  hold     {"on (locked)" if data.get("hold") else "off"}')
        print(f'  battery  {data["battery"]} raw')
        if data.get('drive'):
            print(f'  drive    {data["drive"]}')
        if data.get('cpu'):
            print(f'  cpu      {data["cpu"]["hz"] / 1e6:g} MHz, {data["cpu"]["mips"]} MIPS '
                  f'at 216 MHz, {data["cpu"]["late_ms"]} ms behind real time so far')
        if data.get('video') and data['video']['codec'] != 'none':
            video = data['video']
            print(f'  video    {video["codec"]} {video["width"]}x{video["height"]}, '
                  f'{video["frames"]} frames, {video["missed"]} without a picture')
    elif command == 'tv':
        note = ''
        if data['cable'] and not data['accepted']:
            note = f' ({data["cable_state"] or "no accessory"})'
        print(f'{data["name"]}: TV cable {"in" if data["cable"] else "out"}{note}  '
              f'TV out {"on" if data["running"] else "off"}')
        if data.get('error'):
            print(f'  error    {data["error"]}')
        if data['running']:
            print(f'  signal   {data["standard"].upper()} {data["output"]} {data["scan"]} {data["aspect"]}, '
                  f'{data["fields"]} fields sent')
            print(f'  layers   {", ".join(data["layers"]) or "none"}')
    elif command == 'radio':
        show_radio(data)
    elif command == 'speakers':
        show_speakers(data)
    elif command in ('dock', 'car'):
        show_dock(data)
    elif command == 'headphones':
        print(f'{data["name"]}: headphone jack: {data["jack"]}')
    elif command == 'mic':
        show_mic(data)
    elif command == 'serial':
        print(f'{data["name"]}: accessory {"in" if data["accessory"] else "out"}  '
              f'id {data["id_ohms"]} ohms  supply '
              f'{"on" if data["accessory_power"] else "off"} ({data["accessory_mv"]} mV)')
        print(f'  far end  {data["host_rate"]} bit/s {data["host_format"]}')
        uart = data['uart']
        print(f'  uart     rx {uart["rx"]} tx {uart["tx"]}  {uart["rate"]} bit/s '
              f'{uart["format"]}  UBRDIV {uart["ubrdiv"]}  autobaud {uart["autobaud"]} '
              f'(last count {uart["abr_count"]})')
        print(f'  bytes    rx {uart["rx_bytes"]} ({uart["rx_errors"]} with errors, '
              f'{uart["overruns"]} overruns)  tx {uart["tx_bytes"]}  '
              f'autobauds {uart["autobauds"]}')
        if data.get('socket'):
            print(f'  socket   {data["socket"]}')
    else:
        for key, value in data.items():
            if value is not None:
                print(f'{key}: {value}')


def add_dock_commands(commands, kind):
    """What a dock and a car ask the iPod."""
    def ask(q, cmd, options=lambda a: {}):
        q.set_defaults(func=lambda a: core.accessory_request(a.name, kind, cmd=cmd,
                                                             **options(a)))

    def below(q):
        q.add_argument('--in', dest='path', action='append', metavar='CATEGORY:INDEX',
                       help='below this entry; repeat it to go deeper')
    ask(commands.add_parser('status', help=f'state of the {kind}'), 'status')
    ask(commands.add_parser('attach', help='show the attached screen again'), 'attach')
    ask(commands.add_parser('detach', help='give the menus back'), 'detach')
    q = commands.add_parser('press', help='press a button on the remote')
    q.add_argument('button', help='play-pause, next, volume-up, ...')
    q.add_argument('--hold', type=float, metavar='S', help='seconds (default: a short press)')
    ask(q, 'press', lambda a: {'button': a.button, 'hold': a.hold})
    ask(commands.add_parser('now-playing', help='what the iPod says it plays'), 'now-playing')
    q = commands.add_parser('browse', help='list a category of the library')
    q.add_argument('category', help='playlists, artists, albums, genres, songs, composers, '
                   'audiobooks or podcasts')
    below(q)
    q.add_argument('--start', type=int, default=0)
    q.add_argument('--count', type=int, help='at most this many (default 100)')
    ask(q, 'browse', lambda a: {'category': a.category, 'path': core.dock_path(a.path),
                                'start': a.start, 'count': a.count})
    q = commands.add_parser('play', help='play the songs of a selection')
    q.add_argument('index', type=int, help='the song to start with')
    below(q)
    ask(q, 'browse', lambda a: {'play': a.index, 'path': core.dock_path(a.path)})
    q = commands.add_parser('cover', help='save the cover of the playing track as a PNG')
    q.add_argument('--out', metavar='FILE')
    q.set_defaults(func=lambda a: core.dock_cover(a.name, a.out, kind))
    q = commands.add_parser('send', help='send any packet and print what comes back')
    q.add_argument('lingo', type=lambda v: int(v, 16), help='hex')
    q.add_argument('packet_command', metavar='command', type=lambda v: int(v, 16), help='hex')
    q.add_argument('data', nargs='?', default='', help='hex')
    q.add_argument('--wait', type=float, default=1.0, metavar='S')
    q.set_defaults(func=lambda a: core.accessory_request(
        a.name, kind, cmd='send', lingo=a.lingo, command=a.packet_command,
        data=a.data, wait=a.wait))
    for q in commands.choices.values():
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')


def main():
    parser = argparse.ArgumentParser(prog='ipodvm', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--json', action='store_true', help='print results as JSON')
    sub = parser.add_subparsers(dest='command', required=True)

    def named(name, help_text):
        p = sub.add_parser(name, help=help_text, description=help_text)
        p.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        p.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
        return p

    p = named('launch', 'boot a RepriseOS CFW image with the complete feature-test configuration')
    p.add_argument('--firmware', required=True, help='reprise.bin under test')
    p.add_argument('--disk', required=True, help='test disk image (cloned, never modified)')
    p.add_argument('--flash', metavar='FILE',
                   help='start from this boot flash image (see `ipodvm flash`) with the '
                        'start-up screens; without a bootloader in it, --firmware is a '
                        'decrypted Apple osos')
    p.add_argument('--loader', metavar='FILE',
                   help='loader.bin for --flash (default: the one next to --firmware)')
    p.add_argument('--boot-key', choices=sorted(core.KEY_NAMES),
                   help='hold this key while the iPod starts, with --flash')
    p.add_argument('--layout', help='core/apple/native/layout.h (default: found from cwd)')
    p.add_argument('--title', help='window title (default: name · repo (branch) · session)')
    p.add_argument('--headless', action='store_true',
                   help='no window (default: SDL window that also accepts keys)')
    p.add_argument('--pause', action='store_true', help='pause after boot')
    p.add_argument('--power', choices=sorted(core.POWER), default='adapter',
                   help='external power the PMU reports (default adapter: idles on the '
                        'Charging screen and never enters standby)')
    p.add_argument('--persist', action='store_true',
                   help='write guest disk changes to the run\'s disk clone (no -snapshot)')
    p.add_argument('--record-audio', action='store_true',
                   help='record the guest\'s audio to the run\'s audio.wav, and what the '
                        'headphones play, radio included, to headphones.wav')
    p.add_argument('--battery', type=int, metavar='RAW',
                   help=f'raw battery reading, 0-{core.MAX_BATTERY} '
                        f'(default {core.DEFAULT_BATTERY})')
    p.add_argument('--sysinfo', metavar='FILE',
                   help='0x120-byte SysInfo block the machine hands the OS instead of its '
                        'default (region flags are the word at 0x94)')
    p.add_argument('--drive', choices=sorted(core.DRIVES),
                   help='report a Toshiba hard disk, an iFlash adapter or the CE-ATA '
                        'disk of the thick 2007 iPod and answer at its speed (default: no '
                        'rotation rate, host speed)')
    p.add_argument('--cpu', choices=core.CPU,
                   help='ipod: run guest code as fast as an iPod classic, with its clock '
                        'changes and caches modelled (default: host speed)')
    p.add_argument('--cpu-mips', type=int, metavar='N',
                   help='pace guest code at N million instructions per second')
    p.add_argument('--qemu-arg', action='append', metavar='ARG',
                   help='extra QEMU argument, repeatable (use --qemu-arg=-global for '
                        'values that start with a dash)')
    p.add_argument('--accessory', action='append', choices=list(core.ACCESSORIES),
                   help='plug this in before the iPod starts (repeatable)')
    p.add_argument('--no-wait', action='store_true', help='return without waiting for boot')
    p.add_argument('--boot-timeout', type=int, default=180)
    p.add_argument('--elf', help='payload.elf matching --firmware, for --profile')
    p.add_argument('--profile', nargs='*', metavar='GLOB',
                   help='profile payload functions matching GLOBs (none = all); needs --elf')
    p.add_argument('--fn', action='append', metavar='0xADDR:NAME',
                   help='also profile a stock-firmware function (repeatable)')
    p.add_argument('--trace', action='store_true', help='record per-call events for Perfetto')
    p.add_argument('--timeline', choices=['host', 'insns'], help='trace time axis (default host)')
    p.add_argument('--signpost', action='store_true', help='emit os_signposts for Instruments')
    p.add_argument('--heap', nargs='*', metavar='0xADDR:KIND[:NAME]',
                   help='track heap allocations through these hooks (none = the stock '
                        '2.0.5 allocator, heap-hooks-2.0.5.txt)')
    p.add_argument('--symbols', metavar='FUNCTIONS_JSONL',
                   help='Ghidra functions.jsonl for naming stock-firmware allocation sites')
    p.add_argument('--fn-file', metavar='PATH',
                   help='more stock-firmware functions to profile, one `0xADDR NAME` per line')
    p.add_argument('--tasks', metavar='PATH',
                   help='task stacks for the profiler, as `profile tasks` writes them')
    p.add_argument('--task-entry', action='append', metavar='0xADDR:NAME',
                   help='an exception entry the profiler names a stack after (repeatable; '
                        '`profile tasks` adds the 2.0.5 IRQ dispatcher itself)')
    p.set_defaults(func=lambda a: core.launch(
        a.name, a.firmware, a.disk, a.layout, a.title, a.headless, a.pause, not a.no_wait,
        a.boot_timeout, a.elf, a.profile, core.fn_specs(a.fn, a.fn_file), a.trace, a.timeline,
        a.signpost, a.heap, a.symbols, power=a.power, persist=a.persist, battery=a.battery,
        record_audio=a.record_audio, sysinfo=a.sysinfo, qemu_args=a.qemu_arg,
        drive=a.drive, cpu=a.cpu, cpu_mips=a.cpu_mips, tasks=a.tasks,
        task_entries=a.task_entry, accessory=a.accessory, flash=a.flash, loader=a.loader,
        boot_key=a.boot_key))

    p = sub.add_parser('flash', help='build a boot flash image for `launch --flash`')
    p.add_argument('--updater', required=True, metavar='AUPD',
                   help='decrypted aupd image of firmware 2.0.x')
    p.add_argument('--bootloader', metavar='IPOD',
                   help='Rockbox bootloader-ipod6g.ipod to start first, for RepriseOS')
    p.add_argument('--out', required=True, help='new boot flash image')
    p.add_argument('--json', action='store_true', default=argparse.SUPPRESS)
    p.set_defaults(func=lambda a: core.build_flash(a.updater, a.out, a.bootloader))

    p = sub.add_parser('disk', help='clone a test disk and install theme packs')
    p.add_argument('--base', required=True, help='disk image to clone (never modified)')
    p.add_argument('--out', required=True, help='new disk image')
    p.add_argument('--themes', help='directory mirroring /themes (e.g. classic/default.bin)')
    p.add_argument('--keep-themes', action='store_true',
                   help='keep packs already on the base disk')
    p.add_argument('--copy', action='append', default=[], metavar='SRC:/DEST',
                   help='copy a file onto the disk, e.g. build/x.rvx:/Reprise/Extensions/x.rvx')
    p.add_argument('--firmware-partition', metavar='OSOS',
                   help='put this decrypted Apple osos on the firmware partition')
    p.add_argument('--json', action='store_true', default=argparse.SUPPRESS)
    p.set_defaults(func=lambda a: core.prepare_disk(
        a.base, a.out, a.themes, not a.keep_themes,
        [tuple(c.split(':', 1)) for c in a.copy], a.firmware_partition))

    p = named('screen', 'read the screen: title, rows, selected row, values')
    p.set_defaults(func=lambda a: screen.screen(a.name))

    p = named('goto', 'navigate by row names, e.g. "Settings/Theme" (from the main menu)')
    p.add_argument('path', help='row labels separated by /')
    p.add_argument('--here', action='store_true', help='start from the current screen')
    p.set_defaults(func=lambda a: screen.goto(a.name, a.path, not a.here))

    p = named('key', 'resume, send keys (each waits for the screen to settle), screenshot')
    p.add_argument('keys', nargs='+', help='ret w q e a d s, or select menu up down prev next play')
    p.add_argument('--pause', action='store_true', help='pause afterwards')
    p.set_defaults(func=lambda a: core.key(a.name, a.keys, a.pause))

    for which in ('select', 'menu'):
        p = named(which, f'press {which.title()} and verify the screen changed, retrying safely')
        p.add_argument('--attempts', type=int, default=3)
        p.add_argument('--settle', type=float, default=25.0,
                       help='extra guest run time before calling a press dropped')
        p.add_argument('--region', metavar='X,Y,W,H',
                       help='compare only this area (e.g. the title bar on animated screens)')
        p.add_argument('--pause', action='store_true', help='pause afterwards')
        p.set_defaults(func=lambda a: core.button(
            a.name, a.command, core.parse_region(a.region), a.attempts, a.settle, a.pause))

    p = named('shot', 'save a screenshot (default: next file in the run\'s shots/)')
    p.add_argument('output', nargs='?')
    p.add_argument('--tv', action='store_true', help='the TV picture instead of the LCD')
    p.set_defaults(func=lambda a: core.screenshot(a.name, a.output, a.tv))

    p = named('wait', 'run the guest until the screen changes or settles')
    p.add_argument('--until', choices=['change', 'stable', 'asleep'], default='stable')
    p.add_argument('--timeout', type=float, default=60)
    p.add_argument('--interval', type=float, default=2)
    p.add_argument('--region', metavar='X,Y,W,H')
    p.add_argument('--pause', action='store_true', help='pause afterwards')
    p.add_argument('--speed', type=int,
                   help=f'guest speed during the wait, restored afterwards '
                        f'(default {core.ASLEEP_SPEED} for --until asleep, else unchanged)')
    p.set_defaults(func=lambda a: core.wait(
        a.name, a.until, a.timeout, a.interval, core.parse_region(a.region), a.pause,
        a.speed))

    p = named('run', 'resume the guest (for N seconds, then pause, if given)')
    p.add_argument('seconds', nargs='?', type=float)
    p.add_argument('--speed', type=int,
                   help='guest speed for the N seconds, restored afterwards')
    p.set_defaults(func=lambda a: core.resume(a.name, a.seconds, a.speed))
    named('pause', 'pause the guest').set_defaults(func=lambda a: core.pause(a.name))
    named('status', 'run state, PC/LR, standby (asleep), power, speed, hold, '
          'battery').set_defaults(
        func=lambda a: core.status(a.name))
    named('hibernate', 'enter 2.0.5 deep sleep from standby').set_defaults(
        func=lambda a: core.hibernate(a.name))
    named('wake-hibernate', 'resume 2.0.5 from its hibernation header').set_defaults(
        func=lambda a: core.wake_hibernate(a.name))
    p = named('power', 'plug in or unplug external power on the running VM')
    p.add_argument('power', choices=sorted(core.POWER))
    p.set_defaults(func=lambda a: core.set_power(a.name, a.power))
    text = 'plug or pull a USB cable, eject, or move blocks over USB'
    p = sub.add_parser('usb', help=text, description=text)
    usb = p.add_subparsers(dest='usb_command', required=True)
    q = usb.add_parser('plug', help='plug into a computer: enumerate and mount '
                       '(disk mode), or --charge-only')
    q.add_argument('--no-mount', action='store_true',
                   help='enumerate and configure, send no SCSI commands')
    q.add_argument('--charge-only', action='store_true', help='VBUS only, as from a charger')
    q.set_defaults(func=lambda a: core.usb_plug(a.name, not a.no_mount, a.charge_only))
    usb.add_parser('unplug', help='pull the cable').set_defaults(
        func=lambda a: core.usb_unplug(a.name))
    usb.add_parser('eject', help='eject as the Finder does').set_defaults(
        func=lambda a: core.usb_eject(a.name))
    q = usb.add_parser('play', help='send sound to an iPod with USB Audio In (default: 1 kHz)')
    q.add_argument('--tone', type=int, metavar='HZ')
    q.add_argument('--wav', metavar='FILE')
    q.add_argument('--rate', type=int, choices=(44100, 48000), help='of a tone (default 48000)')
    q.set_defaults(func=lambda a: core.usb_play(a.name, a.tone, a.wav, a.rate))
    usb.add_parser('silence', help='stop it').set_defaults(func=lambda a: core.usb_silence(a.name))
    usb.add_parser('status', help='cable, bus and mount state').set_defaults(
        func=lambda a: core.usb_status(a.name))
    q = usb.add_parser('read', help='read blocks over USB mass storage')
    q.add_argument('lba', type=lambda v: int(v, 0))
    q.add_argument('count', nargs='?', type=int, default=1)
    q.add_argument('--out', help='write the blocks to this file')
    q.set_defaults(func=lambda a: core.usb_read(a.name, a.lba, a.count, a.out))
    q = usb.add_parser('write', help='write a file at a block over USB mass storage')
    q.add_argument('lba', type=lambda v: int(v, 0))
    q.add_argument('file')
    q.set_defaults(func=lambda a: core.usb_write(a.name, a.lba, a.file))
    for q in usb.choices.values():
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
    text = 'connect or pull a TV cable on the dock connector'
    p = sub.add_parser('tv', help=text, description=text)
    tv = p.add_subparsers(dest='tv_command', required=True)
    q = tv.add_parser('plug', help='cable in; the TV window opens when the iPod starts TV out')
    q.add_argument('--type', choices=list(core.TV_SIGNALS), default='composite')
    q.set_defaults(func=lambda a: core.tv_plug(a.name, a.type))
    tv.add_parser('unplug', help='cable out').set_defaults(func=lambda a: core.tv_unplug(a.name))
    tv.add_parser('status', help='cable, signal and the layers on the TV').set_defaults(
        func=lambda a: core.tv_status(a.name))
    for q in tv.choices.values():
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
    text = 'plug or pull a serial accessory on the dock connector'
    p = sub.add_parser('serial', help=text, description=text)
    serial = p.add_subparsers(dest='serial_command', required=True)
    q = serial.add_parser('plug', help='accessory in: EXTON3 low, identify resistor on '
                          'ADCIN1; set the far end\'s line first')
    q.set_defaults(func=lambda a: core.serial_plug(a.name, a.rate, a.format, a.id))
    serial.add_parser('unplug', help='accessory out').set_defaults(
        func=lambda a: core.serial_unplug(a.name))
    serial.add_parser('status', help='accessory, accessory power and UART state').set_defaults(
        func=lambda a: core.serial_status(a.name, a.rate, a.format, a.id))
    for command, q in serial.choices.items():
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
        if command == 'unplug':
            continue
        q.add_argument('--rate', type=int, help='far end\'s rate in bit/s (default: unchanged, '
                       '57600 at launch)')
        q.add_argument('--format', help='far end\'s frame format, such as 8E1 (default: '
                       'unchanged, 8N1 at launch)')
        q.add_argument('--id', type=int, metavar='OHMS',
                       help='identify resistor in ohms (default: unchanged, 500000 at launch); '
                       'the iPod reads it when the accessory goes in')
    text = 'plug in Apple\'s Radio Remote, which receives made-up stations'
    p = sub.add_parser('radio', help=text, description=text)
    radio = p.add_subparsers(dest='radio_command', required=True)
    q = radio.add_parser('plug', help='radio in; returns once the iPod has accepted it')
    q.add_argument('--stations', metavar='FILE', help='JSON list of stations (see README.md)')
    q.add_argument('--tagging', action='store_true', help='a radio that can also tag songs')
    q.set_defaults(func=lambda a: core.radio_plug(a.name, a.stations, tagging=a.tagging))
    radio.add_parser('unplug', help='radio out').set_defaults(
        func=lambda a: core.accessory_unplug(a.name, 'radio'))
    radio.add_parser('status', help='frequency, station and power').set_defaults(
        func=lambda a: core.accessory_request(a.name, 'radio'))
    q = radio.add_parser('stations', help='replace the stations while the radio is in')
    q.add_argument('file')
    q.set_defaults(func=lambda a: core.accessory_request(
        a.name, 'radio', cmd='stations', stations=core.load_station_file(a.file)))
    q = radio.add_parser('rds', help='change a station\'s name or text')
    q.add_argument('--mhz', type=float, help='the station (default: the tuned one)')
    q.add_argument('--station', help='station name, 8 characters')
    q.add_argument('--text', help='radio text, up to 64 characters')
    q.set_defaults(func=lambda a: core.accessory_request(
        a.name, 'radio', cmd='rds', mhz=a.mhz, station=a.station, text=a.text))
    q = radio.add_parser('press', help='press a button on the Radio Remote')
    q.add_argument('button', choices=['play', 'up', 'down', 'next', 'prev'])
    q.set_defaults(func=lambda a: core.accessory_request(
        a.name, 'radio', cmd='press', button=a.button))
    q = radio.add_parser('tag', help='tag the song that plays, with a radio from --tagging')
    q.add_argument('--title', help='default: the radio text')
    q.add_argument('--artist')
    q.set_defaults(func=lambda a: core.accessory_request(
        a.name, 'radio', cmd='tag', title=a.title, artist=a.artist))
    text = 'plug in a dock microphone or a headset with a remote'
    p = sub.add_parser('mic', help=text, description=text)
    mic = p.add_subparsers(dest='mic_command', required=True)

    def where(q, required=False):
        group = q.add_mutually_exclusive_group(required=required)
        group.add_argument('--dock', dest='where', action='store_const', const='dock')
        group.add_argument('--headset', dest='where', action='store_const', const='headset')

    def sound(q):
        group = q.add_mutually_exclusive_group()
        group.add_argument('--wav', metavar='FILE', help='play this WAV, repeated')
        group.add_argument('--tone', type=float, metavar='HZ', help='a test tone')
        group.add_argument('--silence', action='store_true')
        group.add_argument('--live', action='store_true',
                           help='the Mac\'s microphone; needs a VM with a window')
        q.add_argument('--level', type=float, metavar='DB', help='level in dBFS or gain in dB')
        q.add_argument('--beat', type=float, metavar='HZ',
                       help='swell the tone this often per second')
        q.add_argument('--noise', type=float, metavar='DB', help='noise added at this level')

    def spec(a):
        return core.sound_spec(a.wav, a.tone, a.silence, a.live, a.level, a.beat, a.noise)
    q = mic.add_parser('plug', help='microphone in (default sound: a tone)')
    where(q, required=True)
    sound(q)
    q.set_defaults(func=lambda a: core.mic_plug(a.name, a.where, spec(a)))
    q = mic.add_parser('unplug', help='microphone out')
    where(q)
    q.set_defaults(func=lambda a: core.mic_unplug(a.name, a.where))
    q = mic.add_parser('sound', help='change what the microphone hears')
    where(q)
    sound(q)
    q.set_defaults(func=lambda a: core.mic_sound(a.name, spec(a), a.where))
    q = mic.add_parser('press', help='press a button on the headset\'s remote')
    q.add_argument('button', choices=core.HEADSET_BUTTONS)
    q.add_argument('--count', type=int, default=1, help='clicks (2 = double click)')
    q.add_argument('--hold', type=float, default=core.HEADSET_CLICK, metavar='S',
                   help=f'seconds each press lasts (default {core.HEADSET_CLICK})')
    q.set_defaults(func=lambda a: core.mic_press(a.name, a.button, a.count, a.hold))
    mic.add_parser('status', help='what is in and what it hears').set_defaults(
        func=lambda a: core.mic_status(a.name))
    for q in (*radio.choices.values(), *mic.choices.values()):
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
    text = 'plug in a car kit or dock and let it control the iPod'
    p = sub.add_parser('dock', help=text, description=text)
    dock = p.add_subparsers(dest='dock_command', required=True)
    q = dock.add_parser('plug', help='dock in (default: a display)')
    group = q.add_mutually_exclusive_group()
    for mode, what in (('display', 'browses and shows the attached screen'),
                       ('remote', 'buttons and track info only'),
                       ('transmitter', 'an FM transmitter')):
        group.add_argument(f'--{mode}', dest='mode', action='store_const', const=mode, help=what)
    q.set_defaults(func=lambda a: core.dock_plug(a.name, a.mode or 'display'))
    dock.add_parser('unplug', help='dock out').set_defaults(
        func=lambda a: core.accessory_unplug(a.name, 'dock'))
    add_dock_commands(dock, 'dock')
    text = "plug the iPod into a car's USB port and let the car control it"
    p = sub.add_parser('car', help=text, description=text)
    car = p.add_subparsers(dest='car_command', required=True)
    q = car.add_parser('plug', help='car in (default: iAP2, and iAP1 if the iPod has no iAP2)')
    group = q.add_mutually_exclusive_group()
    group.add_argument('--iap1', dest='protocol', action='store_const', const='iap1')
    group.add_argument('--iap2', dest='protocol', action='store_const', const='iap2',
                       help='needs the iAP2 Accessories extension')
    q.set_defaults(func=lambda a: core.car_plug(a.name, a.protocol))
    car.add_parser('unplug', help='car out').set_defaults(func=lambda a: core.car_unplug(a.name))
    add_dock_commands(car, 'car')
    text = 'plug in a speaker dock with tone presets'
    p = sub.add_parser('speakers', help=text, description=text)
    speakers = p.add_subparsers(dest='speakers_command', required=True)
    q = speakers.add_parser('plug', help='speakers in; the main menu gets a Speakers row')
    q.add_argument('--preset', dest='presets', action='append', metavar='NAME',
                   help='a tone preset of its own, repeatable')
    q.set_defaults(func=lambda a: core.accessory_plug(a.name, 'speakers', presets=a.presets))
    speakers.add_parser('unplug', help='speakers out').set_defaults(
        func=lambda a: core.accessory_unplug(a.name, 'speakers'))
    speakers.add_parser('status', help='the preset the iPod chose').set_defaults(
        func=lambda a: core.accessory_request(a.name, 'speakers'))
    for q in speakers.choices.values():
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
    text = 'plug in or pull plain headphones'
    p = sub.add_parser('headphones', help=text, description=text)
    jack = p.add_subparsers(dest='headphones_command', required=True)
    jack.add_parser('plug', help='headphones in').set_defaults(
        func=lambda a: core.set_headphones(a.name, True))
    jack.add_parser('unplug', help='headphones out; the jack stays empty').set_defaults(
        func=lambda a: core.set_headphones(a.name, False))
    jack.add_parser('status', help='what is in the jack').set_defaults(
        func=lambda a: core.headphones_status(a.name))
    for q in jack.choices.values():
        q.add_argument('-n', '--name', default='vm', help='VM name (default: vm)')
        q.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                       help='print results as JSON')
    p = named('hold', 'move the Hold switch on the running VM (on = locked)')
    p.add_argument('position', choices=['on', 'off'])
    p.set_defaults(func=lambda a: core.set_hold(a.name, a.position == 'on'))
    p = named('battery', 'set the raw battery reading on the running VM')
    p.add_argument('raw', type=int, help=f'0-{core.MAX_BATTERY}')
    p.set_defaults(func=lambda a: core.set_battery(a.name, a.raw))
    p = named('speed', 'run guest time N times faster on the running VM (1 = real time)')
    p.add_argument('factor', type=int)
    p.set_defaults(func=lambda a: core.set_speed(a.name, a.factor))
    named('quit', 'stop the VM').set_defaults(func=lambda a: core.quit_vm(a.name))
    p = named('hmp', 'run a raw HMP command (e.g. "info registers")')
    p.add_argument('line', nargs='+')
    p.set_defaults(func=lambda a: core.hmp(a.name, ' '.join(a.line)))

    p = named('peek', 'read guest memory over the GDB stub')
    p.add_argument('address')
    p.add_argument('length', nargs='?', type=lambda v: int(v, 0), default=64)
    p.set_defaults(func=lambda a: core.peek(a.name, a.address, a.length))
    p = named('poke', 'write guest memory (live patch); prints the bytes it replaced')
    p.add_argument('address')
    p.add_argument('values', nargs='+', help='hex bytes (e.g. 1eff2fe1), or words with --word')
    p.add_argument('--word', action='store_true',
                   help='values are 32-bit little-endian words (e.g. 0xe12fff1e)')
    p.set_defaults(func=lambda a: core.poke(a.name, a.address,
                                            core.poke_bytes(a.values, a.word)))
    p = named('break', 'run until a breakpoint or watchpoint hits and report the state')
    p.add_argument('points', nargs='+', metavar='POINT',
                   help='ADDR (odd = Thumb), hw:ADDR, or w:/r:/a:ADDR[:LEN] watchpoints')
    p.add_argument('--keys', nargs='+', default=[], help='keys to send once the guest runs')
    p.add_argument('--timeout', type=float, default=60)
    p.add_argument('--hits', type=int, default=1, help='hits to collect before stopping')
    p.add_argument('--dump', action='append', metavar='ADDR|REG:LEN',
                   help='memory to read at each hit, e.g. r0:64 (repeatable)')
    p.add_argument('--stack', type=lambda v: int(v, 0), default=64,
                   help='bytes from SP to read at each hit (default 64)')
    p.set_defaults(func=lambda a: core.debug_break(
        a.name, a.points, a.keys, a.timeout, a.dump, a.stack, a.hits))
    p = named('step', 'single-step the paused guest')
    p.add_argument('count', nargs='?', type=int, default=1)
    p.set_defaults(func=lambda a: core.step(a.name, a.count))
    p = named('reg', 'set a register of the paused guest')
    p.add_argument('register', help='r0-r15, sp, lr, pc or cpsr')
    p.add_argument('value')
    p.set_defaults(func=lambda a: core.set_register(a.name, a.register, a.value))
    p = sub.add_parser('list', help='list VMs under /tmp/ipodvm')
    p.add_argument('--json', action='store_true', default=argparse.SUPPRESS)
    p.set_defaults(func=lambda a: core.list_vms())
    p = sub.add_parser('prune', help='delete stopped run directories')
    p.add_argument('names', nargs='*', help='stopped runs to delete (default: by age)')
    p.add_argument('--days', type=float, default=7,
                   help='delete stopped runs launched more than this many days ago')
    p.add_argument('--dry-run', action='store_true', help='only report what would go')
    p.add_argument('--json', action='store_true', default=argparse.SUPPRESS)
    p.set_defaults(func=lambda a: core.prune(a.days, a.names, a.dry_run))

    p = named('profile', 'control the function and heap profiler')
    p.add_argument('action', choices=['dump', 'heap', 'reset', 'start', 'stop', 'keys', 'tasks'],
                   help='heap: dump and show only the heap section; tasks: read the '
                        'guest task table and charge instructions per task from now on')
    p.add_argument('keys', nargs='*', help='for `keys`: inputs to profile')
    p.add_argument('--settle', type=float, default=0,
                   help='for `keys`: extra run time after the last key before the dump')
    p.add_argument('--top', type=int, default=25)
    p.add_argument('--out', help='summary JSON path (default: run dir)')

    def run_profile(a):
        if a.action == 'keys':
            if not a.keys:
                raise core.Failure('profile keys needs at least one key')
            return core.profile_keys(a.name, a.keys, a.settle, a.out)
        if a.action in ('dump', 'heap'):
            return core.profile_dump(a.name, a.out)
        if a.action == 'tasks':
            return core.profile_tasks(a.name, a.out)
        return core.profile_control(a.name, a.action)
    p.set_defaults(func=run_profile)

    p = named('instruments', 'record the QEMU process with xctrace and open it in Instruments')
    p.add_argument('--template', default='Time Profiler')
    p.add_argument('--time', type=int, help='record N seconds (default: until Ctrl-C)')
    p.add_argument('--no-open', action='store_true')
    p.add_argument('keys', nargs='*', help='inputs to send once recording has started')
    p.set_defaults(func=lambda a: core.instruments(
        a.name, a.template, a.time, a.keys, not a.no_open))

    args = parser.parse_args()
    try:
        show(args.command, args.func(args), args)
    except core.Failure as error:
        print(f'ipodvm: {error}', file=sys.stderr)
        raise SystemExit(1)


if __name__ == '__main__':
    main()
