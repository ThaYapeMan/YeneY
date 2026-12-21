# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Check both timer decisions on a retained row starting at 30.5 s."""
import os
from statistics import median
import time

from fixture import query_clock, wait_fast, with_fixture


def exercise(c):
    cli, mac, sonos, tap = (c[key] for key in ('cli', 'mac', 'sonos', 'tap'))
    log = lambda: (c['base'] / 'bridge.log').read_text()
    sonos.realtime = True
    cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:2]), mac)
    c['select_item'](0)
    # Hold the first response short so the far seek must install a new row.
    assert tap.http_gate.held.wait(5)
    time.sleep(.65)
    cli('time 30.5', mac)
    wait_fast(lambda: 'reason=seek-partial edits=2' in log(), 'partial row', 15)
    assert 'origin_ms=30500' in log()
    wait_fast(lambda: 'queue row complete occurrence=2 ' in log(), 'partial row complete')
    time.sleep(1.5)

    # Only the first target loses half a second on the way to the speaker.
    for target, landing, reports in [('40', '00:00:09', 1), ('36.5', '00:00:06', 0)]:
        offset = len(log())
        start = len(sonos.requests)
        last = next(r['when'] for r in reversed(tap.records) if r.get('event') == 'STMt')
        time.sleep((last + .32 - time.monotonic()) % 1)
        cli('time ' + target, mac)
        seek = wait_fast(lambda: next((r for r in sonos.requests[start:] if r[0] == 'Seek'), None), 'seek')
        assert seek[1]['Unit'] == 'REL_TIME' and seek[1]['Target'] == landing, seek
        # Compare LMS track time to row time plus the origin using T2's limits.
        time.sleep(1.05)
        errors = []
        for _ in range(120):
            _, reported, renderer, _ = query_clock(c)
            errors.append(reported - (30500 + renderer))
            time.sleep(.025)
        actual = log()[offset:].count('fractional seek occurrence=')
        within = sum(abs(e) <= 30 for e in errors)
        print(target, landing, 'reports', actual, 'median', median(errors), 'within 30 ms', within, flush=True)
        assert actual == reports
        assert abs(median(errors)) <= 10 and within >= 114, errors


if __name__ == '__main__':
    os.environ.update(YENEY_QUEUE_PACING='off', YENEY_FAKE_WEBSOCKET='1',
                      YENEY_POSITION_SOURCE='websocket', YENEY_REAL_LMS_NAV_INVARIANTS='1',
                      YENEY_NAV_CASE='R-forward', YENEY_NAV_MEDIA='flac')
    with_fixture(exercise)
