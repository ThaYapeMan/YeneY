# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Inject late connected and held controller packets on loopback LMS."""
from pathlib import Path
import os
import shutil
import statistics
import struct
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
PLUGIN = ROOT.parent / 'lms-exact-position'
PIN = '4fc36b7a69e56d2f52c8002709662aa4225fe27e'


def check_plugin():
    if not (PLUGIN / 'Plugins/ExactPosition/Plugin.pm').is_file():
        raise SystemExit(f'Missing Exact Position plugin checkout at {PLUGIN} (expected {PIN})')
    commit = subprocess.check_output(['git', '-C', PLUGIN, 'rev-parse', 'HEAD'], text=True).strip()
    if commit != PIN or subprocess.check_output(['git', '-C', PLUGIN, 'status', '--porcelain'], text=True).strip():
        raise SystemExit(f'Expected a clean Exact Position plugin checkout at {PLUGIN} at {PIN}; found {commit}')
    print(f'Exact Position fixture uses plugin commit {commit}', flush=True)


sys.path.insert(0, str(ROOT / 'tests'))
from timing_room_real_lms import query_clock


def install_plugin(base):
    target = base / 'cache/InstalledPlugins/Plugins/ExactPosition'
    shutil.copytree(PLUGIN / 'Plugins/ExactPosition', target)
    if mode := os.environ.get('PLUGIN_FAULT'):
        with (target / 'Plugin.pm').open('ab') as out:
            out.write((PLUGIN / 'tests/faults.pm').read_bytes())
        if mode != 'runtime':
            (target / 'startup-fault').write_text(mode + '\n')


def wait_fast(predicate, label, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if result := predicate():
            return result
        time.sleep(.0005)
    raise AssertionError(label)


class Order:
    def __init__(self):
        self.hold_a = self.hold_b = False
        self.late_a = []
        self.pending_b = []
        self.b_sent = threading.Event()
        self.a_reading = None
        self.a_eof = threading.Event()
        self.lock = threading.Lock()

    def packet(self, record, packet, target):
        with self.lock:
            if self.hold_a and record.get('event') == 'STMc' and self.a_reading is None:
                self.a_reading = struct.unpack_from('!I', packet, 33)[0]
                self.late_a.append((target, packet))
                return
            if self.hold_a and self.a_reading is not None and record['op'] == 'DSCO':
                self.a_eof.set()
                return
            if (self.hold_b and record.get('command') in ('q', 's', 'f')) or (
                    self.pending_b and record['direction'] == 'server'):
                self.pending_b.append((target, packet))
                if record.get('command') == 's':
                    self.b_sent.set()
                return
            target.sendall(packet)

    def release(self, side):
        with self.lock:
            held = self.late_a if side == 'a' else self.pending_b
            setattr(self, 'hold_' + side, False)
            for target, packet in held:
                target.sendall(packet)
            held.clear()


def run(c):
    cli, mac, sonos, rows, base, proxy, tap = (
        c[key] for key in ('cli', 'mac', 'sonos', 'window_ids', 'base', 'proxy', 'tap')
    )
    def exact():
        return dict(field.split(':', 1) for field in cli('exactposition ?', mac)[2:] if ':' in field)

    log = lambda: (base / 'bridge.log').read_text()
    sonos.realtime = True
    # Hold the queued successor after it has started and give the audible row
    # enough time for its immutable audio to complete before forcing seeks.
    cli('playlistcontrol cmd:load track_id:' + ','.join(rows[:2]), mac)
    c['select_item'](0)
    wait_fast(lambda: 'queue row complete occurrence=1 ' in log(), 'frame-zero row completed')
    uri = c['items']()[0]['uri']
    wait_fast(lambda: sonos.position['TrackURI'] == uri, 'initial renderer row')
    wait_fast(lambda: exact().get('streaming_index') == '1', 'successor streamed ahead')

    order = Order()
    tap.order = order
    order.hold_a = True
    earlier, later = float(os.environ.get('LATE_A', '55')), float(os.environ.get('LATE_B', '50'))
    pass_status = threading.Event()
    pass_exact = threading.Event()
    early_a = os.environ.get('EARLY_A') == '1'
    def hold_status(wire):
        if order.a_reading is not None:
            if b' status ' in wire:
                pass_status.wait(.7)
            if early_a and b' exactposition ?' in wire:
                pass_exact.wait(.7)
        return None
    proxy.request_hook = hold_status
    before = len(sonos.requests)
    log_at = len(log())
    cli(f'time {earlier:g}', mac)
    wait_fast(lambda: order.a_reading is not None, 'A connected report intercepted')
    wait_fast(order.a_eof.is_set, 'A audio delivered before opening B')
    if early_a:
        order.release('a')
        wait_fast(lambda: exact().get('connected_jiffies_ms') == str(order.a_reading),
                  'A connected report reached LMS before B')
    order.hold_b = True
    cli(f'time {later:g}', mac)
    wait_fast(order.b_sent.is_set, 'B start intercepted')
    before_release = exact()
    assert before_release.get('start_s') == f'{later:g}' and 'connected_jiffies_ms' not in before_release, before_release
    if early_a:
        pass_exact.set()
        if os.environ.get('STARTING') != '1':
            wait_fast(lambda: any(f'start_s%3A{later:g} ' in r['reply'] and
                                  'connected_jiffies_ms' not in r['reply']
                                  for r in proxy.records if ' exactposition ' in r['request']),
                      'B answer without an A connected reading')
            time.sleep(.005)
        print(f'EARLY A reading={order.a_reading} B offset={later:g} without connected reading', flush=True)
    else:
        order.release('a')
        paired = wait_fast(lambda: (result if result.get('connected_jiffies_ms') == str(order.a_reading) else None)
                           if (result := exact()) else None, 'LMS paired A report with B start')
        print(f'FORCED B offset={paired["start_s"]} A reading={order.a_reading}', flush=True)
        assert paired.get('start_s') == f'{later:g}', paired
        if os.environ.get('STARTING') != '1':
            wait_fast(lambda: any(f'connected_jiffies_ms%3A{order.a_reading}' in r['reply'] and
                                  f'start_s%3A{later:g} ' in r['reply'] for r in proxy.records),
                      'matching late connected report reached bridge')
            time.sleep(.005)
    pass_status.set()
    wait_fast(lambda: any(r[0] == 'Seek' for r in sonos.requests[before:]), 'A renderer decision')
    order.release('b')
    wait_fast(lambda: 'kind=seek' in log()[log_at:] and
              len([r for r in sonos.requests[before:] if r[0] == 'Seek']) >= 2,
              'B renderer decision')
    time.sleep(.5)
    errors = []
    for _ in range(120):
        _, reported, renderer, _ = query_clock(c)
        errors.append(reported - renderer)
        time.sleep(.02)
    median = statistics.median(errors)
    within = sum(abs(e) <= 30 for e in errors) / len(errors)
    mutations = [(name, fields) for name, fields, *_ in sonos.requests[before:] if name in (
        'Seek', 'Play', 'Stop', 'AddURIToQueue', 'AddMultipleURIsToQueue', 'RemoveTrackRangeFromQueue'
    )]
    print('MUTATIONS', mutations, flush=True)
    print(f'CLOCK median_ms={median:.3f} within_30={within:.4f}', flush=True)
    print(log()[log_at:], flush=True)
    assert sonos.position['TrackURI'] == uri and c['bridge'].poll() is None
    assert not any('relay fault=' in line or 'worker fault=' in line for line in log()[log_at:].splitlines())
    assert all(name == 'Seek' for name, _ in mutations)
    target = f'00:00:{int(later):02}'
    decisions = [line for line in log()[log_at:].splitlines() if 'Exact Position seek ' in line]
    assert len(decisions) == 2, decisions
    assert (decisions[0].endswith('reason=no-connected-reading') if early_a else
            decisions[0].endswith(f' start_ms={int(later * 1000)}')), decisions
    assert decisions[1].endswith(f' start_ms={int(later * 1000)}'), decisions
    assert len(mutations) == 2, mutations
    assert mutations[-1][1]['Target'] == target and abs(median) <= 10 and within >= .95


def with_fixture(driver, plugin=True, bridge_environment=None, direct=False, setup=install_plugin):
    import runpy
    check_plugin()
    return runpy.run_path(str(ROOT / 'tests/real_lms_test.py'), run_name='__main__', init_globals={
        'exact_position_scenario': driver,
        'setup_exact_position': setup if plugin else None,
        'bridge_environment': bridge_environment or {},
        'direct_slimproto': direct,
    })


if __name__ == '__main__':
    with_fixture(run)
