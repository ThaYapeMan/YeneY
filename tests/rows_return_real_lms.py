# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Return to a retained queue through a renderer GET, with a real LMS."""
import os
from pathlib import Path
import runpy
import time
from urllib.request import urlopen

from queue_group_test import WRITES
from queue_pacing_study_test import expected_wav


def switch(s, uri, track, count):
    with s.lock:
        s.uri = uri
        s.transport_state = 'STOPPED'
        s.position.update(Track='1', TrackURI=track, RelTime='00:00:00')
    s.notify_transport(dict(AVTransportURI=uri, CurrentTrackURI=track, CurrentTrack='1',
                            TransportState='STOPPED', NumberOfTracks=str(count)))


def leave(c, ids):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))
    cli('playlistcontrol cmd:load track_id:' + ','.join(ids), mac)
    wait(lambda: len(c['items']()) == len(ids) and s.transport_state == 'PLAYING', 15, 'album')
    rows = c['items']()
    queue = s.uri
    s.notify_transport()
    time.sleep(.6)
    before = len(s.requests)
    other = 'x-sonos-http:service'
    switch(s, other, other, 1)
    wait(lambda: cli('mode ?', mac)[-1] == 'stop', 8, 'external stop')
    time.sleep(.5)
    actual = [x[3:] for x in cli('status 0 100 tags:u', mac) if x.startswith('id:')]
    print('stopped playlist', actual, 'expected', ids, flush=True)
    assert actual == ids
    switch(s, queue, rows[0]['uri'], len(rows))
    time.sleep(.4)
    return rows, before


def run(c):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))
    rows, before = leave(c, c['window_ids'])
    c['select_item'](3)
    s.notify_transport()
    with urlopen(rows[3]['uri'], timeout=10) as response:
        assert response.read()[44:] == expected_wav(c['base'] / 'input-3.wav')[44:]
    wait(lambda: cli('mode ?', mac)[-1] == 'play' and cli('playlist index ?', mac)[-1] == '3', 8, 'index 3')
    time.sleep(.6)
    text = (c['base'] / 'bridge.log').read_text()
    mutations = [line for line in text.splitlines() if 'LMS mutation' in line]
    writes = [r for r in s.requests[before:] if r[0] in WRITES]
    print(mutations, writes, flush=True)
    assert len(mutations) == 2 and 'command=stop' in mutations[0] and 'command=playlist index 3' in mutations[1]
    assert not writes and 'status=404' not in text and 'selection issued lms_index=3' in text
    print('PASS row 4 full PCM, LMS index 3, one selection, no speaker writes')


os.environ['YENEY_QUEUE_PACKED_REAL_LMS'] = 'rows'
runpy.run_path(str(Path(__file__).with_name('real_lms_test.py')), init_globals={
    'exact_position_scenario': run, 'bridge_environment': {'YENEY_QUEUE_FORMAT': 'wav', 'YENEY_QUEUE_PACING': 'off'}})
