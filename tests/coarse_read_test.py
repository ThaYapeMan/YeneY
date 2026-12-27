# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""A normal speaker poll must leave the last confirmed second intact."""
import os
import threading
import time
from queue_binary_test import Binary, Device


def sample_read(h, second, edge, outage=False):
    # Anchor the request to a real SOAP poll, then hold the next reply.
    s = h.sonos
    anchor, inside, release = (threading.Event() for _ in range(3))

    def barrier(action, args):
        # The LMS reader is independent of the pending speaker response.
        if action != 'GetPositionInfo':
            return
        if not anchor.is_set():
            anchor.set()
        else:
            inside.set()
            assert release.wait(2)

    s.before_action = barrier
    try:
        assert anchor.wait(2)
        time.sleep(.31)
        assert not inside.is_set()
        if edge:
            with s.lock:
                s.position['RelTime'] = f'00:00:{second:02}'
        before = h.elapsed()
        assert not inside.is_set() and inside.wait(1)
        if outage:
            # One complete second without an answer permits one second of progress.
            time.sleep(1.1)
        during = h.elapsed()
    finally:
        del s.before_action
        release.set()
    time.sleep(.08)
    after = h.elapsed()
    print('speaker', second, 'before/during/after', before, during, after, flush=True)
    return before, during, after


def exercise(move):
    # Hold a whole second through two reads to expose an extrapolation jump.
    h = Binary(rates=(44100,))
    try:
        h.state(1, 0)
        h.until(lambda: h.packets('STMs'))
        time.sleep(3.5)
        if move:
            device = object.__new__(Device)
            device.server = h.sonos
            args = dict(InstanceID='0', Unit='REL_TIME', Target='00:00:18')
            assert device.action('AVTransport', 'Seek', args) == ({}, None)
        else:
            with h.sonos.lock:
                h.sonos.position["RelTime"] = "00:00:01"
        first = 18 if move else 1
        print('move' if move else 'steady', flush=True)
        h.until(lambda: h.elapsed() == first * 1000, 3)
        edge = sample_read(h, first + 1, True)
        same = sample_read(h, first + 1, False)
        target = (first + 1) * 1000
        outage = sample_read(h, first + 2, True, outage=True)
        return edge, same, target, outage
    finally:
        h.close()


if __name__ == '__main__':
    os.environ['YENEY_POSITION_SOURCE'] = 'upnp'
    # Report both paths even when the first one regresses.
    for edge, same, target, outage in (exercise(False), exercise(True)):
        # Recovery must not undo elapsed time when the answer agrees.
        assert outage == (target, target + 1000, target + 1000), outage
        for sample, confirmed in ((edge, target - 1000), (same, target)):
            before, pending, after = sample
            # No fractional progress is known during a routine whole-second poll.
            assert before == pending == confirmed, sample
            assert pending <= after == target, sample
