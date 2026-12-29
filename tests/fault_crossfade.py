# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""A bridge that owns the queue must notice crossfade being re-enabled."""
import time
from captured_app_test import Playback, run


def check(c):
    room = Playback(c)
    room.ready()
    assert not room.s.crossfade
    mark = len(room.log.read_text())
    room.app.crossfade(True)
    time.sleep(3)
    # Either a diagnostic or a corrective action would show detection.
    lines = [line for line in room.log.read_text()[mark:].splitlines() if 'crossfade' in line.lower()]
    print('crossfade enabled', room.s.crossfade, 'diagnostics', lines)
    assert lines or not room.s.crossfade, 'bridge must notice crossfade during ownership'


if __name__ == '__main__':
    run(check)
