# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise pause during LMS buffering and the renderer's first Play."""
import sys
import time

from captured_app_test import Playback, run


class Start(Playback):
    def __init__(self, c, delay):
        # The renderer plays before the bridge can report its audible start.
        self.c = c
        self.s = c['sonos']
        self.s.realtime = True
        self.s.drop_reply = lambda action, args: action == 'Play' and len(self.s.actions('Play')) == 1 and time.sleep(.8)
        start = time.monotonic()
        self.cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:4]))
        time.sleep(max(0, start + delay/1000 - time.monotonic()))
        self.sent = time.monotonic()
        self.cli('pause 1')

    def held(self):
        # Check both clocks across the three-second deadline.
        time.sleep(max(0, self.sent + 2.5 - time.monotonic()))
        before = self.s.position.milliseconds(), self.cli('time ?')
        time.sleep(max(0, self.sent + 3 - time.monotonic()))
        result = self.s.transport_state, self.cli('mode ?')
        assert result == ('PAUSED_PLAYBACK', 'pause'), result
        assert before == (self.s.position.milliseconds(), self.cli('time ?'))
        assert len(self.s.actions('Pause')) == len(self.s.actions('Play')) == 1
        return before[0]

    def resume(self, held):
        # A fresh selection would reset the renderer coordinate.
        seeks = len(self.s.actions('Seek'))
        self.cli('play')
        self.wait(lambda: self.s.transport_state == 'PLAYING', 'resumed')
        assert held <= self.s.position.milliseconds() < held + 500
        # The fake buffers on resume before its audible clock begins moving.
        self.wait(lambda: self.s.position.milliseconds() > held, 'audible resume')
        time.sleep(.5)
        assert self.s.position.milliseconds() >= held + 500
        assert len(self.s.actions('Seek')) == seeks
        assert self.cli('mode ?') == 'play'
        self.wait(lambda: len(self.s.items) == 4, 'four rows')
        self.s.prefetch_row(2)
        self.s.finish_row()

    def successor(self):
        # Count audible starts even if LMS moves twice to the same index.
        self.wait(lambda: self.cli('playlist index ?') == '1', 'second row')
        time.sleep(1)
        assert self.s.position['Track'] == '2' and self.s.transport_state == 'PLAYING'
        assert self.cli('playlist index ?') == '1'
        assert len(self.c['packets']('STMs')) == 2


def check(c):
    # A newer listener command supersedes any buffered pause.
    case = sys.argv[1]
    room = Start(c, int(case) if case.isdigit() else 250)
    if case == 'play':
        time.sleep(.5)
        room.cli('play')
        time.sleep(3)
        assert (room.s.transport_state, room.cli('mode ?')) == ('PLAYING', 'play')
    else:
        held = room.held()
        if case == 'next':
            room.cli('playlist index +1')
        else:
            room.resume(held)
        room.successor()
    print('PASS early pause', case)


if __name__ == '__main__':
    run(check)
