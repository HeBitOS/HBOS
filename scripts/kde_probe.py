#!/usr/bin/env python3
"""Collect boot evidence with a bounded VM lifetime and an immutable base disk.

No pass verdict is inferred from process names or non-black pixels. Review the
screenshots and serial log to determine which acceptance criteria were met.
"""
import argparse
import fcntl
import json
import os
from pathlib import Path
import socket
import subprocess
import shutil
import time


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', required=True)
    ap.add_argument('--smp', type=int, default=2)
    ap.add_argument('--seconds', type=int, default=240)
    ap.add_argument('--mem', default='6144M')
    ap.add_argument('--audio', action='store_true', help='route AC97 output to host PulseAudio')
    ap.add_argument('--pcap', action='store_true', help='capture QEMU user-network frames to network.pcap')
    ap.add_argument('--writable', action='store_true',
                    help='write guest changes to the specified test image instead of using a temporary snapshot')
    ap.add_argument('--qemu-debug', action='store_true',
                    help='capture guest exceptions, resets, and guest errors to qemu.trace')
    ap.add_argument('--display', choices=('none', 'gtk', 'sdl'), default='none')
    ap.add_argument('--open-url', help='type a URL in Chromium with QMP keyboard input')
    ap.add_argument('--open-url-at', type=int, default=90,
                    help='seconds after boot before typing the URL')
    ap.add_argument('--konsole-command',
                    help='click the Konsole window and type this command after Plasma starts')
    ap.add_argument('--konsole-command-at', type=int, default=150,
                    help='earliest second to type --konsole-command')
    ap.add_argument('--mouse-at', type=int,
                    help='seconds after boot before moving and clicking the QEMU mouse')
    ap.add_argument('--mouse-point', action='append',
                    help='guest-screen x,y click target; repeat for multiple clicks '
                         '(default: taskbar launcher at 40,1035)')
    ap.add_argument('--mouse-gain-x', type=float, default=1.0,
                    help='relative-motion calibration multiplier for the x axis')
    ap.add_argument('--mouse-gain-y', type=float, default=1.0,
                    help='relative-motion calibration multiplier for the y axis')
    ap.add_argument('--allow-bad-context', action='store_true',
                    help='continue a bounded input diagnostic after scheduler warnings')
    ap.add_argument('--iso', default='build/hbos-bios.iso')
    ap.add_argument('--img', default='build/hbos-kde-chromium.img')
    a = ap.parse_args()
    out = Path(a.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    if (out / 'serial.log').exists():
        ap.error('output directory already contains a run')
    with open('/tmp/hbos-vm.lock', 'w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        qmp_path = str(out / 'qmp.sock')
        cmd = ['qemu-system-x86_64', '-m', a.mem, '-smp', str(a.smp),
               '-enable-kvm', '-cpu', 'host', '-display', a.display, '-vga', 'std',
               '-no-reboot', '-device', 'ich9-ahci,id=ahci',
               '-drive', f'id=disk0,file={a.img},format=raw,if=none',
               '-device', 'ide-hd,drive=disk0,bus=ahci.0',
               '-netdev', 'user,id=n1', '-device', 'e1000,netdev=n1']
        if not a.writable:
            cmd.append('-snapshot')
        if a.qemu_debug:
            cmd += ['-no-shutdown', '-d', 'guest_errors,cpu_reset,int',
                    '-D', str(out / 'qemu.trace')]
        if a.pcap:
            cmd += ['-object', f'filter-dump,id=netdump,netdev=n1,file={out / "network.pcap"}']
        if a.audio:
            cmd += ['-audiodev', 'pa,id=snd',
                    '-device', 'AC97,audiodev=snd']
        cmd += [
               '-cdrom', a.iso, '-boot', 'd',
               '-qmp', f'unix:{qmp_path},server=on,wait=off',
               '-monitor', f'unix:{out / "mon.sock"},server=on,wait=off',
               '-serial', f'file:{out / "serial.log"}']
        (out / 'command.json').write_text(json.dumps(cmd, indent=2))
        with open(out / 'qemu.err', 'w') as err:
            proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=err)
            t0 = time.monotonic()
            try:
                sock = socket.socket(socket.AF_UNIX)
                sock.settimeout(5)
                while not os.path.exists(qmp_path):
                    if proc.poll() is not None or time.monotonic() - t0 > 20:
                        raise RuntimeError('QEMU did not start; see qemu.err')
                    time.sleep(.1)
                sock.connect(qmp_path)
                stream = sock.makefile('rwb', buffering=0)
                json.loads(stream.readline())

                def qmp(name, **args):
                    stream.write((json.dumps({'execute': name, 'arguments': args}) + '\n').encode())
                    while True:
                        reply = json.loads(stream.readline())
                        if 'error' in reply:
                            raise RuntimeError(reply['error'])
                        if 'return' in reply:
                            return reply['return']

                qmp('qmp_capabilities')
                selected = False
                url_sent = False
                command_sent = False
                mouse_sent = False
                next_shot = 30
                elapsed = 0.0
                while proc.poll() is None:
                    elapsed = time.monotonic() - t0
                    log = (out / 'serial.log').read_text(errors='replace')
                    if not selected and 'Select boot mode' in log:
                        qmp('human-monitor-command', **{'command-line': 'sendkey k'})
                        selected = True
                        print(f'{elapsed:.1f}s selected KDE', flush=True)
                    if (a.open_url and not url_sent and
                            elapsed >= a.open_url_at and
                            '[EXEC] pid=' in log and
                            '/usr/lib/chromium/chromium' in log):
                        keymap = {'.': 'dot', '/': 'slash', ':': 'shift-semicolon',
                                  '-': 'minus', '_': 'shift-minus',
                                  '?': 'shift-slash', '=': 'equal', '&': 'shift-7'}
                        for char in 'abcdefghijklmnopqrstuvwxyz0123456789':
                            keymap[char] = char
                        for char in 'ABCDEFGHIJKLMNOPQRSTUVWXYZ':
                            keymap[char] = 'shift-' + char.lower()
                        for command in ('mouse_move 100 -100', 'mouse_move 100 -100',
                                        'mouse_move 100 -100', 'mouse_move 100 -100',
                                        'mouse_button 1', 'mouse_button 0'):
                            qmp('human-monitor-command', **{'command-line': command})
                            time.sleep(.2)
                        qmp('human-monitor-command', **{'command-line': 'sendkey ctrl-l'})
                        time.sleep(.3)
                        for char in a.open_url:
                            key = keymap.get(char)
                            if key is None:
                                raise RuntimeError(f'unsupported URL key: {char!r}')
                            qmp('human-monitor-command', **{
                                'command-line': f'sendkey {key} 90'})
                            time.sleep(.05)
                        qmp('human-monitor-command', **{'command-line': 'sendkey ret'})
                        url_sent = True
                        print(f'{elapsed:.1f}s typed URL: {a.open_url}', flush=True)
                    if (a.konsole_command and not command_sent and
                            elapsed >= a.konsole_command_at and
                            'Plasma Shell startup completed' in log):
                        keymap = {' ': 'spc', '-': 'minus', '.': 'dot',
                                  '/': 'slash', ':': 'shift-semicolon',
                                  ';': 'semicolon', '&': 'shift-7',
                                  '_': 'shift-minus'}
                        for char in 'abcdefghijklmnopqrstuvwxyz0123456789':
                            keymap[char] = char
                        for char in 'ABCDEFGHIJKLMNOPQRSTUVWXYZ':
                            keymap[char] = 'shift-' + char.lower()
                        dx, dy = 300 - 960, 350 - 540
                        while dx or dy:
                            sx = max(-30, min(30, dx))
                            sy = max(-30, min(30, dy))
                            if sx == 0 and dx: sx = 1 if dx > 0 else -1
                            if sy == 0 and dy: sy = 1 if dy > 0 else -1
                            qmp('human-monitor-command', **{
                                'command-line': f'mouse_move {sx} {sy}'})
                            dx -= sx
                            dy -= sy
                            time.sleep(.15)
                        qmp('human-monitor-command', **{'command-line': 'mouse_button 1'})
                        qmp('human-monitor-command', **{'command-line': 'mouse_button 0'})
                        time.sleep(.5)
                        for char in a.konsole_command:
                            key = keymap.get(char)
                            if key is None:
                                raise RuntimeError(
                                    f'unsupported Konsole command key: {char!r}')
                            qmp('human-monitor-command', **{
                                'command-line': f'sendkey {key} 90'})
                            time.sleep(.05)
                        qmp('human-monitor-command', **{'command-line': 'sendkey ret'})
                        command_sent = True
                        print(f'{elapsed:.1f}s typed Konsole command: '
                              f'{a.konsole_command}', flush=True)
                    if (a.mouse_at is not None and not mouse_sent and
                            elapsed >= a.mouse_at and
                            ('Plasma Shell startup completed' in log)):
                        points = a.mouse_point or ['40,1035']
                        cursor_x, cursor_y = 960, 540
                        for point in points:
                            try:
                                target_x, target_y = map(int, point.split(',', 1))
                            except ValueError:
                                raise RuntimeError('--mouse-point must be x,y')
                            dx = round((target_x - cursor_x) * a.mouse_gain_x)
                            dy = round((target_y - cursor_y) * a.mouse_gain_y)
                            commands = []
                            while dx or dy:
                                sx = max(-60, min(60, dx))
                                sy = max(-60, min(60, dy))
                                if sx == 0 and dx: sx = 1 if dx > 0 else -1
                                if sy == 0 and dy: sy = 1 if dy > 0 else -1
                                commands.append(f'mouse_move {sx} {sy}')
                                dx -= sx
                                dy -= sy
                            commands.extend(('mouse_button 1', 'mouse_button 0'))
                            for command in commands:
                                qmp('human-monitor-command', **{'command-line': command})
                                time.sleep(.18)
                            cursor_x, cursor_y = target_x, target_y
                            time.sleep(1.0)
                        mouse_sent = True
                        print(f'{elapsed:.1f}s clicked guest coordinates '
                              f'{",".join(points)}', flush=True)
                    bad_context = '[SCHED] BAD CTX' in log
                    panic = ('System halted.' in log or
                             (bad_context and not a.allow_bad_context))
                    if elapsed >= next_shot or elapsed >= a.seconds or panic:
                        tag = f'{int(elapsed):04d}'
                        ppm = out / f'{tag}.ppm'
                        qmp('screendump', filename=str(ppm))
                        png = out / f'{tag}.png'
                        try:
                            from PIL import Image
                            Image.open(ppm).save(png)
                        except ImportError:
                            converter = shutil.which('magick') or shutil.which('convert')
                            if not converter:
                                raise RuntimeError('Pillow or ImageMagick is required to convert QEMU screenshots')
                            subprocess.run([converter, str(ppm), str(png)], check=True)
                        ppm.unlink()
                        print(f'{elapsed:.1f}s frames={log.count("HBOS_WL_FB_FRAME")} '
                              f'traps={log.count("[TRAP]")} bad_ctx={bad_context} '
                              f'panic={panic} '
                              f'serial={len(log)} shot={tag}.png', flush=True)
                        if a.qemu_debug:
                            try:
                                status = qmp('query-status')
                                print(f'{elapsed:.1f}s qemu_status={status.get("status")} '
                                      f'running={status.get("running")}', flush=True)
                            except Exception as exc:
                                print(f'{elapsed:.1f}s qemu_status_error={exc}', flush=True)
                        next_shot += 30
                    if elapsed >= a.seconds or panic:
                        break
                    time.sleep(1)
                if proc.poll() is not None and elapsed < a.seconds:
                    print(f'{elapsed:.1f}s QEMU exited early rc={proc.returncode}',
                          flush=True)
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
if __name__ == '__main__':
    main()
