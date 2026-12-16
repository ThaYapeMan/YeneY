# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise automatic renderer boundaries against public LMS commands and STAT."""
import json
import time
from timing_room_real_lms import query_clock


def writes(s, mark):
    # Exclude polling and queue reads from the renderer command budget.
    return [action for action, *_ in s.requests[mark:]
            if not action.startswith('Get') and action != 'Browse']


def clock_error(c, start, truth, at):
    # Project the public queue status anchor to the LMS query midpoint.
    path = c['base']/('stream-pacing-' + b'Study'.hex() + '.json')
    status = json.loads(path.read_text())['playback']
    stamp = status.get('position_mono_ms')
    if stamp is None or stamp < start*1000 or status['position_precision'] != 'ms':
        return float('inf')
    return abs(status['position_ms'] + at*1000 - stamp - truth)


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
    stable = exported = None
    while time.monotonic() - start < 1.5:
        at, value, truth, held = query_clock(c)
        if held or abs(value-truth) > 30:
            stable = None
        elif stable is None:
            stable = round(1000*(at-start))
        if clock_error(c, start, truth, at) > 30:
            exported = None
        elif exported is None:
            exported = round(1000*(at-start))
        time.sleep(.02)
    index = c['cli']('playlist index ?', c['mac'])[-1]
    result = (s.transport_state, int(s.position['Track']), index,
              len(c['packets']('STMs'))-count, writes(s, mark))
    print('boundary', expected, result, 'stable_ms', stable, 'export_ms', exported, flush=True)
    assert result == ('PLAYING', expected, str(expected-1), 1, []), result
    assert exported is not None and exported <= 500, exported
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
    if mode == '1':
        switch_at_end(c)


def switch_at_end(c):
    # LMS may have prepared a successor using the previous policy.
    s, cli, mac, wait = (c[k] for k in ('sonos', 'cli', 'mac', 'wait'))
    cli('playlist repeat 0', mac)
    cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:3]), mac)
    wait(lambda: len(c['items']()) == 3 and s.transport_state == 'PLAYING')
    time.sleep(1)
    cli('playlist index 2', mac)
    wait(lambda: s.position['Track'] == '3')
    time.sleep(1)
    for mode, target in [(1, 'REPEAT_ONE'), (0, 'NORMAL')]:
        cli('time 16', mac)
        wait(lambda: s.position.milliseconds() >= 16000)
        time.sleep(1)
        mark = len(s.requests)
        start = time.monotonic()
        cli(f'playlist repeat {mode}', mac)
        wait(lambda: s.play_mode == target, 2, target)
        print('live change ms', target, round(1000*(time.monotonic()-start)), flush=True)
        time.sleep(max(0, 24 - s.position.milliseconds()/1000))
        assert writes(s, mark) == ['SetPlayMode'], writes(s, mark)
        mark = len(s.requests)
        count = len(c['packets']('STMs'))
        s.finish_row()
        time.sleep(1.5)
        if mode:
            assert writes(s, mark) == [] and s.position['Track'] == '3'
            assert len(c['packets']('STMs')) == count+1
            assert cli('playlist index ?', mac)[-1] == '2'
            assert 0 < float(cli('time ?', mac)[-1]) < 3
        else:
            assert s.transport_state == 'STOPPED' and cli('mode ?', mac)[-1] == 'stop'
            assert len(c['packets']('STMs')) == count
    print('PASS repeat on and off during final track', flush=True)
