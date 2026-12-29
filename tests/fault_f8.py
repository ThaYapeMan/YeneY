# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Early LMS Next must keep the speaker playing and its queue populated."""
import time
from captured_app_test import Playback, run


def check(c):
    # Delay the first Play acknowledgement to expose the one-row window.
    c['sonos'].drop_reply = lambda action, args: action == 'Play' and time.sleep(1.4)
    room = Playback(c, connect=False)
    speaker = room.s
    # Observe the live queue before its delayed expansion.
    # Start measuring from the actual speaker state, even during Play acknowledgement.
    time.sleep(1)
    print('initial tracks', len(speaker.items))
    assert len(speaker.items) == 1, 'fixture already expanded the queue'
    mark = len(speaker.requests)
    room.cli('playlist index +1')
    time.sleep(4)
    commands = [(name, args) for name, args, *_ in speaker.requests[mark:]]
    print('actions', [name for name, _ in commands if not name.startswith('Get')])
    assert not any(name in ('Stop', 'RemoveTrackRangeFromQueue', 'RemoveAllTracksFromQueue')
                   for name, _ in commands), 'early Next must neither stop nor empty the only row'


if __name__ == '__main__':
    run(check)
