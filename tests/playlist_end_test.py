# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise both orders of the final stop and return to the first owned URI."""
import os
import time

from queue_binary_test import Binary


def final_row(source):
    # Keep both rows in the queue and establish the final clock before it resets.
    os.environ.update(YENEY_POSITION_SOURCE=source,
                      YENEY_FAKE_WEBSOCKET='1' if source == 'websocket' else '0')
    h = Binary(rates=(44100, 44100))
    try:
        h.state(1)
        h.until(lambda: len(h.packets('STMs')) == 1)
        h.state(1, 23)
        h.until(lambda: h.elapsed() >= 22000)
        time.sleep(1)
        h.state(2)
        h.until(lambda: len(h.packets('STMs')) == 2)
        h.state(2, 23)
        h.until(lambda: h.elapsed() >= 22000)
        time.sleep(1)
        return h
    except Exception:
        h.close()
        raise


def wrap(h, order):
    # Let the position read return row one before the transport read sees STOPPED.
    speaker = h.sonos
    if order == 'row-first':
        with speaker.lock:
            if speaker.local_api:
                speaker.local_api.buffering_seconds = 0  # No buffering event on the measured wrap.
            speaker.position_hook = lambda: setattr(speaker, 'transport_state', 'STOPPED')
            speaker.position = dict(Track='1', TrackURI=speaker.items[0]['uri'], RelTime='00:00:00')
        h.until(lambda: speaker.transport_state == 'STOPPED')
        speaker.notify_transport(dict(TransportState='STOPPED'))
    else:
        # In reverse order the last row is still visible when the stop arrives.
        h.state(2, 23, 'STOPPED')
        h.until(lambda: h.packets('STMu'))
        h.state(1, 0, 'STOPPED')


def natural_wrap(source, order):
    # Count decisions as well as end packets so a retry loop is visible on failure.
    h = final_row(source)
    try:
        wrap(h, order)
        time.sleep(1.5)
        log = (h.base/'bridge.log').read_text()
        decisions = [line for line in log.splitlines() if 'end decision=natural' in line]
        ends = len(h.packets('STMu'))
        print(source, order, 'natural decisions', len(decisions), 'STMu', ends, flush=True)
        if ends != 1:
            print('\n'.join(line for line in log.splitlines() if 'speaker event itemId=' in line or
                            'field=CurrentTrack ' in line or 'field=TransportState ' in line))
        assert len(decisions) == ends == 1, decisions[:2]
        assert 'stop' not in h.commands, h.commands
    finally:
        h.close()


if __name__ == '__main__':
    for source in ('websocket', 'upnp'):
        for order in ('row-first', 'stop-first'):
            natural_wrap(source, order)
