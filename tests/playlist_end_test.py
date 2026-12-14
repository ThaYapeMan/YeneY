# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise both orders of the final stop and return to the first owned URI."""
import json
import os
import time

from queue_binary_test import Binary, HTTP


def final_row(source, seconds=23):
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
        h.state(2, seconds)
        h.until(lambda: h.elapsed() >= (seconds - 1) * 1000)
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


def playback(h):
    # Read the room state exposed to clients.
    return json.loads((h.base/('stream-pacing-'+b'Study'.hex()+'.json')).read_text())['playback']


def restart(h, row):
    # Start directly from LMS without an intervening quit or forced speaker state.
    mark = len(h.sonos.requests)
    starts = len(h.packets('STMs'))
    h.index = row - 1
    h.model.streaming = row
    source = HTTP(h.bodies[h.index])
    h.sources.append(source)
    h.lms.strm('s', source, fmt='f', rate=44100)
    h.until(lambda: len(h.packets('STMs')) == starts + 1)
    writes = [action for action, args, _, _ in h.sonos.requests[mark:]
              if not action.startswith('Get') and action != 'Browse']
    assert writes.count('Play') == 1, writes
    assert 'AddURIToQueue' in writes[:writes.index('Play')], writes
    assert 'Seek' in writes[:writes.index('Play')], writes
    assert h.sonos.transport_state == 'PLAYING'
    uri = h.sonos.position['TrackURI']
    playing = next(item for item in h.items() if item['uri'] == uri)
    assert playing['metadata']['title'] == h.titles[row - 1], playing
    assert h.packets('STMs')[-1]['playing_occurrence'] == row
    print('PASS restart row', row, writes, 'STMs', starts + 1, flush=True)


def natural_wrap(source, order):
    # Count decisions, packets and reads after the two-second settling deadline.
    h = final_row(source)
    try:
        wrap(h, order)
        deadline = time.monotonic() + 2
        time.sleep(3.2)
        log = (h.base/'bridge.log').read_text()
        decisions = [line for line in log.splitlines() if 'end decision=natural' in line]
        ends = len(h.packets('STMu'))
        assert len(decisions) == ends == 1, (len(decisions), ends, decisions[:2])
        assert 'stop' not in h.commands, h.commands
        assert 'state=STOPPED occurrence=2' in log
        status = playback(h)
        assert status['state'] == 'STOPPED', status
        if source == 'websocket':
            assert 'speaker event itemId=1 position_ms=0.' in log
        for action in ('GetPositionInfo', 'GetTransportInfo', 'GetMediaInfo'):
            times = [r[3] for r in h.sonos.actions(action) if r[3] >= deadline]
            assert all(b-a >= .4 for a, b in zip(times, times[1:])), (action, times)
        print('PASS', source, order, 'one natural decision, one STMu, no stop, STOPPED, steady polls', flush=True)
        restart(h, 1 if source == 'websocket' else 2)
    finally:
        h.close()


def not_an_end(playing):
    # Distinguish an early external stop from a return that continues playing.
    h = final_row('upnp', 23 if playing else 5)
    try:
        if playing:
            h.index = 0  # LMS also selects the first row.
            h.state(1)
            h.until(lambda: len(h.packets('STMs')) == 3)
            assert playback(h)['state'] == 'PLAYING'
        else:
            h.state(1, 0, 'STOPPED')
            h.until(lambda: 'stop' in h.commands)
        assert not h.packets('STMu')
        assert 'end decision=natural' not in (h.base/'bridge.log').read_text()
        print('PASS no natural end on', 'playing return' if playing else 'early stop', flush=True)
    finally:
        h.close()


if __name__ == '__main__':
    for source in ('websocket', 'upnp'):
        for order in ('row-first', 'stop-first'):
            natural_wrap(source, order)
    not_an_end(False)
    not_an_end(True)
