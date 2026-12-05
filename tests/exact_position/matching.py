# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Give two seek reports the same initial clock sample and verify each match."""
import os
from pathlib import Path
import re
import struct
import subprocess
import time

from fixture import ROOT, wait_fast, with_fixture

binary = Path(os.environ.get('YENEY_ACCEPTANCE_BINARY', ROOT / 'yeney'))
symbols = subprocess.check_output(['nm', '-S', '-C', str(binary)], text=True)
line = next(row for row in symbols.splitlines() if row.endswith(' yeney::Player::Impl::reportConnected()'))
start, size = (int(value, 16) for value in line.split()[:2])
control = Path(os.environ['CONNECTED_CLOCK_CONTROL'])
with_control = {
    'LD_PRELOAD': os.environ['CONNECTED_CLOCK_LIBRARY'],
    'SEEKPOS_CLOCK_CONTROL': str(control),
    'SEEKPOS_CLOCK_BEGIN': f'{start:x}',
    'SEEKPOS_CLOCK_END': f'{start+size:x}',
}


def run(c):
    cli, mac, base, sonos, rows, tap = (c[key] for key in ('cli', 'mac', 'base', 'sonos', 'window_ids', 'tap'))
    log = lambda: (base/'bridge.log').read_text()
    exact = lambda: dict(word.split(':', 1) for word in cli('exactposition ?', mac)[2:] if ':' in word)
    if os.environ.get('WITHHOLD_EXACT_POSITION') == '1':
        # Leave discovery intact and withhold the per-seek answers.
        wait_fast(lambda: 'Exact Position available' in log(), 'plugin discovery')
        c['proxy'].request_hook = lambda wire: b'' if b' exactposition ?' in wire else None
    cli('playlistcontrol cmd:load track_id:' + ','.join(rows[:2]), mac)
    c['select_item'](0)
    wait_fast(lambda: 'queue row complete occurrence=1 ' in log(), 'initial frame-zero publication')
    uri = c['items']()[0]['uri']
    readings = []
    matches = []
    for label, second in [('A', 20), ('B', 12)]:
        wait_fast(lambda: exact().get('streaming_index') == '1', 'successor ready before seek')
        offset, calls, packets = len(log()), len(sonos.requests), len(tap.records)
        control.write_text(label)
        cli(f'time {second}', mac)
        seeks = lambda: [r for r in sonos.requests[calls:] if r[0] == 'Seek']
        wait_fast(seeks, f'seek {label} rendered')
        evidence = log()[offset:]
        reports = [r for r in tap.records[packets:] if r.get('event') == 'STMc']
        assert reports, evidence
        reading = struct.unpack_from('!I', bytes.fromhex(reports[0]['body']), 25)[0]
        assert seeks()[0][1]['Target'] == f'00:00:{second:02}' and sonos.position['TrackURI'] == uri
        readings.append(reading)
        matches.append(f' start_ms={1000 * second}' in evidence)
        print(evidence, flush=True)
        print(f'{label} report_ms={reading} target={second}', flush=True)
        time.sleep(.15)
        assert len(seeks()) == 1, (label, seeks(), log()[offset:])
    offered = re.findall(r'clock fixture [AB] first_sample_ms=(\d+)', log())
    assert len(offered) == 2 and offered[0] == offered[1], log()
    assert readings[0] != readings[1], readings
    assert all(matches), matches
    print(f'T3e same first clock samples {offered}, different STMc readings {readings}, both offsets matched', flush=True)


with_fixture(run, bridge_environment=with_control)
