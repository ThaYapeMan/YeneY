# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise both orders of the periodic timer and the successor header."""
import os
import sys
import time

from scenarios import run, with_fixture


def exercise(c):
    # Anchor the delay to the last periodic tick after the whole-second
    # control. Put the next tick either side of the successor's HTTP header.
    cli = c['cli']
    tap = c['tap']
    log = c['base'] / 'bridge.log'
    phase = sys.argv[1]
    marker = 'fractional seek occurrence='
    whole = None

    def timed(command, *args, **kwargs):
        nonlocal whole
        if command == 'time 12.5':
            whole = log.read_text().count(marker)
            last = next(r['when'] for r in reversed(tap.records) if r.get('event') == 'STMt')
            delay = (last + {'timer': .32, 'header': .60}[phase] - time.monotonic()) % 1
            time.sleep(delay)
        return cli(command, *args, **kwargs)

    c['cli'] = timed
    try:
        run(c)
    finally:
        # Keep the actual wire values, including the zero header, on failure.
        for _, fields, _, start, *_ in (r for r in c['sonos'].requests if r[0] == 'Seek'):
            reports = [(round(1000*(r['when']-start)), r['event'], int(r['body'][86:94], 16))
                       for r in tap.records if r['op'] == 'STAT' and 0 <= r['when']-start < 2]
            print(fields['Target'], reports, flush=True)
    # No extra report for 20 s, exactly one for 12.5 s.
    crossings = [line for line in log.read_text().splitlines() if marker in line]
    print('whole', whole, 'fractional', len(crossings)-whole, crossings)
    assert whole == 0 and len(crossings) == 1, crossings


if __name__ == '__main__':
    os.environ.update(YENEY_QUEUE_PACING='off', YENEY_FAKE_WEBSOCKET='1',
                      YENEY_POSITION_SOURCE='websocket', YENEY_REAL_LMS_NAV_INVARIANTS='1',
                      YENEY_NAV_CASE='S4', YENEY_NAV_MEDIA='flac', POSITIONS='20,12.5')
    with_fixture(exercise)
