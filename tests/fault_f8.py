# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Early LMS Next must keep the speaker playing and its queue populated."""
import sys
import time

from captured_app_test import Playback, run
from queue_sonos_fake import request


class Jump(Playback):
    def __init__(self, c, delay, burst):
        # Expose the one-row window even at the last requested delay.
        self.trace = []
        self.lag = .65 if burst else max(1.4, delay + .2)
        c['sonos'].drop_reply = self.record
        super().__init__(c, connect=False)
        self.initial = self.s.items[0]['uri']
        time.sleep(delay)
        print('initial tracks', len(self.s.items), flush=True)
        assert len(self.s.items) == 1, 'fixture already expanded the queue'
        self.mark = len(self.trace)

    def record(self, action, args):
        # Sample every change while the imitation still holds its SOAP lock.
        s = self.s
        self.trace.append((action, args, s.transport_state, [r['uri'] for r in s.items], s.position['TrackURI']))
        if action == 'Play':
            time.sleep(self.lag)
            # At two seconds the client has already closed the reply socket.
            return self.lag > 2

    def move(self, target):
        # A missing row may cost one add before selection. Later expansion is separate.
        mark = len(self.trace)
        previous = self.s.position['TrackURI']
        self.cli('playlist index ' + str(target))
        self.wait(lambda: self.s.position['TrackURI'] != previous, 'new URI')
        self.wait(lambda: any(r[0] == 'Seek' for r in self.trace[mark:]), 'selection')
        actions = [r for r in self.trace[mark:] if not r[0].startswith('Get') and r[0] != 'Browse']
        names = [r[0] for r in actions]
        print('move', target, names, flush=True)
        seek = names.index('Seek')
        assert names[:seek] in ([], ['AddURIToQueue'], ['AddMultipleURIsToQueue']), names
        # The selected URI must be precisely the single missing row, if any.
        before = self.trace[mark-1][3]
        assert seek == int(actions[seek][4] not in before)
        if seek:
            assert len(actions[0][3]) == len(self.trace[mark-1][3]) + 1
        assert actions[seek][1]['Unit'] == 'TRACK_NR'
        assert previous in actions[seek][3]
        assert actions[seek][2] == 'PLAYING'
        assert self.s.items[int(self.s.position['Track']) - 1]['metadata']['title'] == f'Title & {target}'
        self.read(actions[seek][4])
        return actions[seek][4]

    def read(self, uri):
        # A row advertised during the move must still serve its header.
        connection, response = request(uri, byte_range='bytes=0-63')
        try:
            assert response.status in (200, 206) and response.read(4), response.status
        finally:
            response.close()
            connection.close()

    def verify(self, target, uri, moves):
        # Include the delayed expansion, not just the first transport response.
        time.sleep(4)
        commands = [(name, args) for name, args, *_ in self.trace[self.mark:]]
        print('actions', [name for name, _ in commands if not name.startswith('Get')])
        assert not any(name in ('Stop', 'RemoveTrackRangeFromQueue', 'RemoveAllTracksFromQueue')
                       for name, _ in commands), 'early Next must neither stop nor empty the only row'
        assert all(rows or state != 'STOPPED' for _, _, state, rows, _ in self.trace[self.mark:])
        assert not any(a in ('Play', 'SetAVTransportURI', 'Pause') for a, _ in commands)
        assert sum(a == 'Seek' for a, _ in commands) == moves
        assert self.s.transport_state == 'PLAYING' and self.s.position['TrackURI'] == uri
        assert len(self.s.items) == 4 and self.s.items[target]['uri'] == uri
        assert self.cli('playlist index ?') == str(target) and self.cli('mode ?') == 'play'
        log = self.log.read_text()
        assert log.count('ownership acquired') == 1 and '404 Not Found' not in log
        self.read(self.initial)
        assert 'status=404' not in self.log.read_text()
        assert len(self.s.actions('Play')) == 1


def check(c):
    # Back and a second forward choice both arrive during the original startup.
    case = sys.argv[1] if len(sys.argv) > 1 else '1000'
    room = Jump(c, int(case)/1000 if case.isdigit() else .5, not case.isdigit())
    stamp = time.monotonic()
    target = 1
    uri = room.move(target)
    if not case.isdigit():
        target = 0 if case == 'back' else 2
        if case == 'twice':
            assert time.monotonic() - stamp < 1
        uri = room.move(target)
    room.verify(target, uri, 1 if case.isdigit() else 2)
    print('PASS early jump', case)


if __name__ == '__main__':
    run(check)
