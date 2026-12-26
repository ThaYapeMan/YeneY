# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Change repeat after LMS has supplied another copy of the audible row."""
import os
import sys
import time

from exact_position.fixture import wait_fast, with_fixture
from full_row_test import control_move, start_rows
from repeat_real_lms import boundary, writes


def change(c):
    # Prepare row two before changing policy so its URI can serve without a lazy selection.
    s = c['sonos']
    cli = lambda text: c['cli'](text, c['mac'])
    uri = start_rows(c)
    log = c['base']/'bridge.log'
    wait_fast(lambda: 'row complete occurrence=2 ' in log.read_text(), 'stored successor', 10)
    cli('playlist repeat 1')
    wait_fast(lambda: s.play_mode == 'REPEAT_ONE', 'repeat one', 5)
    time.sleep(1)
    cli('playlist index 0')
    wait_fast(lambda: len(c['packets']('STMs')) == 2, 'restart with repeat one', 5)
    # Wait for the duplicate itself, not just the speaker's mode response.
    wait_fast(lambda: 'queue production occurrence=4 ' in log.read_text(), 'prepared repeat', 5)
    time.sleep(1)
    moved = sys.argv[1] != 'plain'
    if moved:
        control_move(c, uri, 15)
        wait_fast(lambda: 'queue production occurrence=6 ' in log.read_text(), 'repeat after move', 5)
    mark = len(s.requests)
    mode = 'NORMAL' if sys.argv[1] == 'off' else 'REPEAT_ALL'
    cli('playlist repeat ' + ('0' if mode == 'NORMAL' else '2'))
    wait_fast(lambda: s.play_mode == mode, mode, 5)
    if moved:
        time.sleep(max(0, 21 - s.position.milliseconds()/1000))
    else:
        time.sleep(1)
    boundary(c, 2)
    assert writes(s, mark) == ['SetPlayMode'], writes(s, mark)
    print('PASS stored successor after repeat one', sys.argv[1], flush=True)


if __name__ == '__main__':
    os.environ.update(YENEY_FULL_ROW='flac', YENEY_FAKE_WEBSOCKET='1',
                      YENEY_POSITION_SOURCE='websocket')
    with_fixture(change)
