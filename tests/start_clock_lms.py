# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""A real LMS timer must retain the fitted origin across a speaker update."""
import os
from pathlib import Path
import time

from full_row_test import start_rows
from exact_position.fixture import with_fixture


def probe(c):
    speaker = c['sonos']
    speaker.local_api.buffering_seconds = 0

    # Join an advancing renderer so subtracting the first sample is observable.
    def initial(action, args):
        if action == 'Play':
            speaker.position.subsecond_ms = 418
        return False

    speaker.drop_reply = initial
    start = time.monotonic()
    start_rows(c)
    samples = []
    while time.monotonic() < start + 6:
        ms = 1000 * float(c['cli']('time ?', c['mac'])[-1])
        samples.append((round((time.monotonic()-start)*1000), ms, speaker.position.milliseconds()))
        time.sleep(.025)
    reports = [(round((r['when']-start)*1000), r['event'], int.from_bytes(bytes.fromhex(r['body'])[43:47], 'big'))
               for r in c['tap'].records if r.get('event') in ('STMs', 'STMt') and r['when'] >= start]
    decreases = [(a, b) for a, b in zip(samples, samples[1:]) if b[1] < a[1]]
    print('STAT', reports, 'drops', decreases, flush=True)
    # A missing start or a second load could conceal the interleaving.
    assert sum(event == 'STMs' for _, event, _ in reports) == 1
    assert samples[-1][1] > 5000
    assert all(len(speaker.actions(k)) == 1 for k in ('Play', 'Seek', 'SetAVTransportURI'))
    assert not decreases


os.environ.update(YENEY_FULL_ROW='flac', YENEY_FAKE_WEBSOCKET='1', YENEY_POSITION_SOURCE='websocket',
                  YENEY_ACCEPTANCE_BINARY=str(Path.cwd() / 'build/start-clock-bridge'))
with_fixture(probe)
