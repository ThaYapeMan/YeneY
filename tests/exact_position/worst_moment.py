# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Measure unforced seeks as the successor starts streaming."""
from itertools import cycle
from statistics import median
import time

from fixture import with_fixture


def run(c):
    cli, mac, base, sonos, ids, wait = (
        c[key] for key in ('cli', 'mac', 'base', 'sonos', 'window_ids', 'wait'))
    log = base / 'bridge.log'
    latencies = []
    for trial, delay in zip(range(1, 97), cycle((0, 1, 3, 6))):
        with log.open() as stream:
            stream.seek(0, 2)
            offset = stream.tell()
            cli('playlistcontrol cmd:load track_id:' + ','.join(ids), mac)
            c['select_item'](0)
            starts = 0
            active = False
            until = time.monotonic() + 14
            while time.monotonic() < until:
                line = stream.readline()
                if not line:
                    time.sleep(.0005)
                    continue
                starts += 'queue command strm s' in line
                active |= 'queue row complete' in line
                if active and starts >= 2:
                    break
            else:
                raise AssertionError(f'Trial {trial}: successor did not start')
        if delay:
            time.sleep(delay / 1000)
        before = len(sonos.requests)
        sent = time.monotonic()
        cli('time 12', mac)
        seeks = lambda: [(fields['Target'], when) for name, fields, _, when
                         in sonos.requests[before:] if name == 'Seek']
        wait(seeks, 6, f'trial {trial} speaker seek')
        time.sleep(.18)
        actual = seeks()
        evidence = log.read_text()[offset:].splitlines()
        assert len(actual) == 1 and actual[0][0] == '00:00:12', (trial, actual, evidence)
        assert any('Exact Position seek occurrence=' in line and 'start_ms=12000' in line
                   for line in evidence), (trial, actual, evidence)
        latency = 1000 * (actual[0][1] - sent)
        latencies.append(latency)
        print(f'T5 trial={trial} delay_ms={delay} target={actual[0][0]} latency_ms={latency:.3f}', flush=True)
        cli('stop', mac)
        wait(lambda: not c['items'](), 10, 'queue released between trials')
    print(f'T5 correct=96/96 latency min/median/max ms='
          f'{min(latencies):.3f}/{median(latencies):.3f}/{max(latencies):.3f}', flush=True)


if __name__ == '__main__':
    with_fixture(run, direct=True)
