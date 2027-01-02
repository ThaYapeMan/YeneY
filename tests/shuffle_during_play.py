# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Change LMS order without interrupting the renderer's current track."""
import sys
import time

from captured_app_test import Playback, run
from repeat_real_lms import writes


class Shuffle(Playback):
    def __init__(self, c, case):
        # Start inside the playlist so both sides of the playing row change.
        self.c = c
        self.s = c['sonos']
        self.s.realtime = True
        self.ids = c['window_ids']
        if case == 'repeat':
            self.cli('playlist repeat 2')
        self.cli('playlistcontrol cmd:load track_id:' + ','.join(self.ids) + ' play_index:2')
        self.wait(lambda: len(self.s.items) == len(self.ids) and self.s.position['Track'] == '3', 'third row')
        self.wait(lambda: self.s.position.milliseconds() >= 1500, 'running clock')
        self.uri = self.s.position['TrackURI']
        assert self.order() == self.ids

    def order(self):
        # The fixture assigns a distinct metadata number to each generated file.
        return [self.ids[int(r['metadata']['title'].split()[-1])] for r in self.s.items]

    def playlist(self):
        # Compare actual playback order, including LMS's changed current index.
        words = self.c['cli'](f'status 0 {len(self.ids)} tags:d', self.c['mac'])
        ids = [w[3:] for w in words if w.startswith('id:')]
        index = int(next(w.split(':')[1] for w in words if w.startswith('playlist_cur_index:')))
        assert len(ids) == len(self.ids) and ids[index] == self.ids[2]
        return ids, index

    def change(self, mode, twice=False):
        # Watch the playing URI throughout the edit, including intermediate layouts.
        mark = len(self.s.requests)
        state = self.s.transport_state
        position = self.s.position.milliseconds()
        started = time.monotonic()
        self.cli('playlist shuffle ' + mode)
        if twice:
            time.sleep(.3)
            assert time.monotonic() - started < 1
            self.cli('playlist shuffle 0')
        expected, index = self.playlist()
        while True:
            elapsed = time.monotonic() - started
            assert self.s.transport_state == state and self.s.position['TrackURI'] == self.uri
            advance = elapsed * 1000 if state == 'PLAYING' else 0
            assert abs(self.s.position.milliseconds() - position - advance) < 100
            if len(self.ids) == 8:
                assert elapsed <= 2, (expected, self.order())
            if self.order() == expected and int(self.s.position['Track']) == index + 1:
                break
            time.sleep(.01)
        commands = writes(self.s, mark)
        print('shuffle', mode, len(expected), round(elapsed, 3), commands, flush=True)
        assert set(commands) <= {'RemoveTrackRangeFromQueue', 'AddMultipleURIsToQueue',
                                 'AddURIToQueue', 'ReorderTracksInQueue'}

    def finish(self):
        # Exercise the actual successor URI and observe the next LMS start.
        expected, index = self.playlist()
        assert self.order() == expected
        self.s.position['RelTime'] = '00:00:21'
        time.sleep(1)
        self.s.prefetch_row(index + 2)
        time.sleep(2)
        self.s.finish_row()
        self.wait(lambda: self.cli('playlist index ?') == str(index + 1), 'LMS successor')
        assert self.s.transport_state == 'PLAYING'
        assert self.order()[int(self.s.position['Track']) - 1] == expected[index + 1]


def check(c):
    # Hold the playback state or prefetch the original successor before the switch.
    case = sys.argv[1]
    room = Shuffle(c, case)
    if case == 'paused':
        room.cli('pause 1')
        room.wait(lambda: room.s.transport_state == 'PAUSED_PLAYBACK', 'paused')
    if case == 'prefetch':
        room.s.position['RelTime'] = '00:00:18'
        # Let the simulated seek finish buffering before measuring continuity.
        room.wait(lambda: room.s.position.milliseconds() >= 18500, 'last six seconds')
        room.s.prefetch_row(4)
    room.change('1', case == 'twice')
    if case == 'off':
        room.change('0')
    if case == 'paused':
        room.cli('pause 0')
        room.wait(lambda: room.s.transport_state == 'PLAYING', 'resumed')
    if case == 'repeat':
        assert room.s.play_mode == 'REPEAT_ALL'
    room.finish()
    print('PASS shuffle during play', case)


if __name__ == '__main__':
    run(check)
