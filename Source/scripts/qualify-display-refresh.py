#!/usr/bin/env python3
"""Qualify a running guest\'s display refresh through the visible app."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import time

LAUNCH = r"""U=$(/usr/bin/stat -f %Su /dev/console); N=$(/usr/bin/id -u "$U")
case "$(/usr/bin/sw_vers -productVersion)" in
10.4|10.4.*) exec "/Library/Application Support/Virtual Intel Mac/GuestTools/opengl-tiger-console" -- /usr/bin/open /tmp/VIMFramePacing.app;;
10.[5-9]|10.[5-9].*) F=$(/bin/ps -ax -o pid=,comm= | /usr/bin/awk '/Finder\.app\/Contents\/MacOS\/Finder$/{print $1; exit}')
  exec /bin/launchctl bsexec "$F" /usr/bin/sudo -S -u "$U" /usr/bin/open /tmp/VIMFramePacing.app </dev/null;;
*) exec /bin/launchctl asuser "$N" /usr/bin/sudo -u "$U" /usr/bin/open /tmp/VIMFramePacing.app;;
esac"""


def grade(times, interval):
    gaps = sorted((b - a) * 1000 for a, b in zip(times, times[1:]))
    if not gaps:
        return {'Frames': 0}
    span = sum(gaps)
    return {'Frames': len(gaps), 'Hz': round(1000 * len(gaps) / span, 3),
            'P50': round(gaps[len(gaps) // 2], 3), 'P99': round(gaps[len(gaps) * 99 // 100], 3),
            'Max': round(gaps[-1], 3), 'Slow': sum(g > interval * 1.5 for g in gaps),
            'Hitches': sum(g > 50 for g in gaps)}


def presented(timing, start, end):
    times = [row[0] for row in timing.get('Trace', []) if row[2] and start <= row[0] <= end]
    if times:
        return times, 'Presented'
    previous = None
    for row in timing.get('UnpresentedTrace', []):
        if row[2] != previous and start <= row[0] <= end:
            times.append(row[0])
        previous = row[2]
    return times, 'Submitted'


def smooth(host, target):
    return bool(host.get('Frames')) and host['Hz'] >= target * 0.9 and \
        host['Slow'] <= host['Frames'] * 0.01 and host['Hitches'] == 0


def drag_finder(request, guest, target):
    left, top, width, _ = guest['Finder'] if guest else (0, 0, 0, 0)
    if not width:
        return {'Frames': 0, 'Error': 'No Finder window.'}
    across, down = guest['Screen']
    x, y = (left + width / 2) / across, (top + 7) / down
    run = request('--pointer-workload', json.dumps({
        'Pattern': 'circle', 'Seconds': 8, 'Hz': 120, 'Origin': [x * 32767, y * 32767],
        'Amplitude': [0.1 * 32767, min(0.2, y) * 32767], 'MarkerRect': [0, 0, 0, 0]}))
    times, clock = presented(run['After']['DistinctPresentationTiming'], run['MotionStart'] + 0.2, run['MotionEnd'])
    return {'HostClock': clock, 'MissedInputs': run['MissedHostTimerTicks'], **grade(times, 1000 / target)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('diagnostics', type=Path, help="the VM's guest diagnostics directory")
    parser.add_argument('--probe', type=Path, required=True, help='guest-refresh-probe built for this guest')
    parser.add_argument('--guest', required=True)
    parser.add_argument('--output', type=Path, required=True, help='new result file')
    parser.add_argument('--tolerance', type=float, default=0.05)
    parser.add_argument('--pacing', type=Path, help='tar of VIMFramePacing.app built for this guest')
    parser.add_argument('--pacing-seconds', type=float, default=10)
    args = parser.parse_args()
    if args.output.exists():
        parser.error('Choose a new output file.')
    source = Path(__file__).resolve().parents[1]
    observations = []

    def request(*command):
        run = subprocess.run([sys.executable, str(source / 'scripts/app-guest-command.py'),
                              str(args.diagnostics), *command], capture_output=True, text=True)
        try:
            result = json.loads(run.stdout)
        except ValueError:
            raise RuntimeError(run.stderr or run.stdout or 'No result; do not replay a running command.')
        observations.append({'Command': command, 'Result': result})
        if run.returncode or result.get('Error') or result.get('ExitCode', 0):
            raise RuntimeError(result.get('Error') or result.get('Stderr') or 'Guest operation failed.')
        return result

    shutil.copyfile(args.probe, args.diagnostics / 'Transfer.bin')
    staged = request('--stage-probe')['Transfer']['Directory'] + '/Transfer.bin'
    request('/bin/chmod', '755', staged)
    probe = json.loads(request(staged)['Stdout'])
    refresh = request('--display-state').get('Refresh', {})

    expected = refresh.get('PreferredRefreshRate') or 60
    adaptive = bool(refresh.get('Adaptive'))
    host_max = refresh.get('HostMaximumRefreshRate') or 60
    current = probe.get('CurrentMode', {}).get('RefreshRate', 0) or probe.get('NominalHz', 0)
    rates = sorted({round(mode[2]) for mode in probe.get('Modes', []) if len(mode) == 3 and mode[2]} or {round(current)})
    measured = probe.get('CallbackHz', 0)
    checks = {
        'AdvertisesConfiguredRates': max(rates or [0]) >= (expected if probe.get('Framebuffer', {}).get('VMsvga2') else 240) - 1,
        'CurrentModeMatchesPolicy': abs(current - expected) <= max(1.0, expected * args.tolerance),
        'DisplayLinkMatchesRate': abs(measured - expected) <= expected * args.tolerance,
    }
    if adaptive and probe.get('Framebuffer', {}).get('VMsvga2'):
        checks['HostDrivesVBL'] = bool(probe['Framebuffer'].get('VIMHostVBLSource')) and refresh.get('HostVsyncSent', 0) > 0
    pacing = None
    if args.pacing:
        shutil.copyfile(args.pacing, args.diagnostics / 'Transfer.bin')
        archive = request('--stage-probe')['Transfer']['Directory'] + '/Transfer.bin'
        request('/bin/sh', '-c', 'rm -rf /tmp/VIMFramePacing.app /tmp/vim-frame-pacing.json && cd /tmp && '
                'tar -xf "$1" && chmod -R a+rX VIMFramePacing.app && echo "$2" > vim-frame-pacing.args && '
                'chmod 644 vim-frame-pacing.args', 'sh', archive, str(args.pacing_seconds))
        request('--display-fingerprint', 'on')
        try:
            started = time.monotonic()
            request('/bin/sh', '-c', LAUNCH)
            guest = None
            time.sleep(args.pacing_seconds + 3)
            while guest is None and time.monotonic() < started + args.pacing_seconds + 60:
                time.sleep(1)
                try:
                    guest = json.loads(request('/bin/cat', '/tmp/vim-frame-pacing.json')['Stdout'])
                except (RuntimeError, ValueError):
                    pass
            finished = time.monotonic()
        finally:
            frame = request('--display-fingerprint', 'off').get('Frame', {})
        timing = frame.get('DistinctPresentationTiming', {})
        span = (finished - args.pacing_seconds + 0.5, finished - 2.5)
        times, clock = presented(timing, *span)
        host_hz = 1 / refresh['HostVsyncInterval'] if refresh.get('HostVsyncInterval', 0) > 0.001 else host_max
        guest_hz = current or expected
        target = min(guest_hz, max(host_hz, host_max))
        draws = (guest or {}).get('Draws', {})
        host = grade(times, 1000 / target)
        pacing = {'TargetHz': round(target, 3), 'HostClock': clock, 'Guest': guest, 'Host': host,
                  'TraceRows': len(timing.get('Trace', [])), 'Window': [round(span[0], 3), round(span[1], 3)]}
        ticks = (guest or {}).get('Ticks', {})
        if ticks.get('Frames'):
            checks['DisplayLinkMatchesRate'] = abs(ticks['Hz'] - expected) <= expected * args.tolerance
        checks['GuestDrawsEveryFrame'] = bool(draws.get('Frames')) and draws.get('Hz', 0) >= guest_hz * 0.95 and \
            draws.get('Slow', 1) <= draws['Frames'] * 0.01 and draws.get('Hitches', 1) == 0
        checks['HostPresentsWithoutStutter'] = smooth(host, target)
        pacing['FinderDrag'] = drag_finder(request, guest, target)
        checks['FinderDragsWithoutStutter'] = smooth(pacing['FinderDrag'], target)
    summary = {'Guest': args.guest, 'Passed': all(checks.values()), 'Checks': checks,
               'Policy': {'Preferred': expected, 'Adaptive': adaptive, 'HostMaximum': host_max, 'Expected': expected},
               'GuestRates': rates, 'Probe': probe, 'Host': refresh, 'Pacing': pacing}
    args.output.write_text(json.dumps({'Summary': summary, 'Commands': observations}, indent=2))
    print(json.dumps(summary, indent=2))
    return 0 if summary['Passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
