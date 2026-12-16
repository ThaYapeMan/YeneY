# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise automatic renderer boundaries against public LMS commands and STAT."""
import time
from timing_room_real_lms import query_clock


def writes(s, mark):
    # Exclude polling and queue reads from the renderer command budget.
    return [action for action, *_ in s.requests[mark:]
            if not action.startswith('Get') and action != 'Browse']


def boundary(c, expected):
    # Read ahead while the old clock still runs, as on both physical rooms.
    s = c['sonos']
    with s.lock:
        s.position['RelTime'] = '00:00:21'
    time.sleep(1)
    s.prefetch_row(expected)
    time.sleep(2)
    mark = len(s.requests)
    count = len(c['packets']('STMs'))
    start = time.monotonic()
    # Prefetched changes stay playing, with no synthetic seek buffering.
    s.local_api.buffering_seconds = 0
    s.finish_row()
    stable = None
    while time.monotonic() - start < 1.5:
        at, value, truth, held = query_clock(c)
        if held or abs(value-truth) > 30:
            stable = None
        elif stable is None:
            stable = round(1000*(at-start))
        time.sleep(.02)
    index = c['cli']('playlist index ?', c['mac'])[-1]
    result = (s.transport_state, int(s.position['Track']), index,
              len(c['packets']('STMs'))-count, writes(s, mark))
    print('boundary', expected, result, 'stable_ms', stable, flush=True)
    assert result == ('PLAYING', expected, str(expected-1), 1, []), result
    assert stable is not None and stable <= 500, stable


def moves(c):
    # A controller selection still moves the renderer once, even across the end.
    s = c['sonos']
    # LMS skip uses the prepared same row under repeat one.
    steps = [('+1', 1), ('2', 3), ('-1', 2)] if s.play_mode == 'REPEAT_ONE' else [
        ('+1', 2), ('-1', 1), ('2', 3), ('+1', 1)]
    for command, row in steps:
        mark = len(s.requests)
        c['cli']('playlist index '+command, c['mac'])
        c['wait'](lambda: int(s.position['Track']) == row, 5, command)
        time.sleep(.6)
        assert writes(s, mark) == ['Seek'], (command, writes(s, mark))
        assert s.actions('Seek')[-1][1]['Unit'] == 'TRACK_NR'
    print('PASS controller moves', flush=True)


def run(c, mode):
    # Establish repeat before acquisition, starting with speaker shuffle enabled.
    s, cli, mac, wait = (c[k] for k in ('sonos', 'cli', 'mac', 'wait'))
    s.realtime = True
    s.play_mode = 'SHUFFLE'
    cli('playlist repeat '+mode, mac)
    cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:3]), mac)
    wait(lambda: len(c['items']()) == 3 and c['packets']('STMs'))
    time.sleep(1)
    target = 'REPEAT_ONE' if mode == '1' else 'REPEAT_ALL'
    actual = [r[1]['NewPlayMode'] for r in s.actions('SetPlayMode')]
    print('takeover', target, actual, flush=True)
    assert actual == [target] and s.play_mode == target, actual
    for row in ([1, 1] if mode == '1' else [2, 3, 1]*2):
        boundary(c, row)
    assert 'LMS mutation' not in (c['base']/'bridge.log').read_text()
    moves(c)
    cli('stop', mac)
    wait(lambda: not c['items']() and s.play_mode == 'SHUFFLE')
    print('PASS renderer repeat', mode, flush=True)
