# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Check both LMS modes before judging either change."""
import time
from captured_app_test import Playback, run


def check(c):
    room = Playback(c)
    room.ready()
    results = []
    # Observe the two buttons separately so shuffle does not mask repeat.
    for action, key in [(room.app.repeat, 'repeat'), (lambda: room.app.shuffle(True), 'shuffle')]:
        action()
        time.sleep(2)
        results.append((room.s.play_mode, room.cli('playlist '+key+' ?')))
    print('speaker / LMS', results)
    assert results == [('REPEAT_ALL', '2'), ('SHUFFLE_NOREPEAT', '1')], 'LMS must follow both buttons'


if __name__ == '__main__':
    run(check)
