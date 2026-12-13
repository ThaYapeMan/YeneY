# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Return to a retained queue through a renderer GET, with a real LMS."""
import os
from pathlib import Path
import runpy
import sys
import time
from urllib.error import HTTPError
from urllib.request import Request, urlopen

from queue_sonos_fake import FiniteDeviceAudio
from queue_group_test import WRITES
from queue_pacing_study_test import expected_wav


def switch(s, uri, track, count):
    with s.lock:
        s.uri = uri
        s.media_count = count
        s.transport_state = 'STOPPED'
        s.position.update(Track='1', TrackURI=track, RelTime='00:00:00')
    s.notify_transport(dict(AVTransportURI=uri, CurrentTrackURI=track, CurrentTrack='1',
                            TransportState='STOPPED', NumberOfTracks=str(count)))


def leave(c, ids, capture=None, away=None):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))
    cli('playlistcontrol cmd:load track_id:' + ','.join(ids), mac)
    wait(lambda: len(c['items']()) == len(ids) and s.transport_state == 'PLAYING', 15, 'album')
    rows = c['items']()
    queue = s.uri
    s.notify_transport()
    time.sleep(.6)
    if capture:
        capture(rows)
    before = len(s.requests)
    other = 'x-sonos-http:service'
    switch(s, other, other, 1)
    wait(lambda: cli('mode ?', mac)[-1] == 'stop', 8, 'external stop')
    time.sleep(.5)
    actual = [x[3:] for x in cli('status 0 100 tags:u', mac) if x.startswith('id:')]
    print('stopped playlist', actual, 'expected', ids, flush=True)
    assert actual == ids
    if away:
        away(rows)
    switch(s, queue, rows[0]['uri'], len(rows))
    time.sleep(.4)
    return rows, before


def navigate(c, rows):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))
    model = FiniteDeviceAudio(s, progressive=True, prefetch=False)
    s.device_audio = model
    try:
        model.start()
        for index in (4, 3, 5):
            c['select_item'](index)
            s.notify_transport()
            wait(lambda: model.current is rows[index] and model.frame > 10000 and
                 int(cli('playlist index ?', mac)[-1]) == index, 8, f'app row {index+1}')
            with model.audio_lock:
                assert model.audio[-600:] == expected_wav(c['base'] / f'input-{index}.wav')[
                    44 + model.frame * 6 - 600:44 + model.frame * 6]
        model.seek(3)
        wait(lambda: s.transport_state == 'PLAYING' and float(cli('time ?', mac)[-1]) >= 3, 5, 'scrub')
        model.pause()
        s.notify_transport()
        wait(lambda: cli('mode ?', mac)[-1] == 'pause', 4, 'pause')
        model.resume()
        s.notify_transport()
        wait(lambda: cli('mode ?', mac)[-1] == 'play', 4, 'resume')
        wait(lambda: model.current is rows[6] and model.frame > 10000 and
             cli('playlist index ?', mac)[-1] == '6', 12, 'natural join')
        assert not s.errors, s.errors
        print('PASS Next, Back, tap, scrub, pause, resume, natural join')
    finally:
        model.close()
        del s.device_audio


def run(c):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))
    rows, before = leave(c, c['window_ids'])
    c['select_item'](3)
    s.notify_transport()
    with urlopen(rows[3]['uri'], timeout=10) as response:
        assert response.status == 200 and response.read() == expected_wav(c['base'] / 'input-3.wav')
    wait(lambda: cli('mode ?', mac)[-1] == 'play' and cli('playlist index ?', mac)[-1] == '3', 8, 'index 3')
    time.sleep(.6)
    text = (c['base'] / 'bridge.log').read_text()
    mutations = [line for line in text.splitlines() if 'LMS mutation' in line]
    writes = [r for r in s.requests[before:] if r[0] in WRITES]
    print(mutations, writes, flush=True)
    sent = [r['request'] for r in c['proxy'].records if ' playlist index ' in r['request']]
    assert sent == [mac + ' playlist index 3'], sent
    assert len(mutations) == 2 and 'command=stop' in mutations[0] and 'command=playlist index 3' in mutations[1]
    assert not writes and 'status=404' not in text and 'selection issued lms_index=3' in text
    print('PASS row 4 full PCM, LMS index 3, one selection, no speaker writes')
    navigate(c, rows)
    text = (c['base'] / 'bridge.log').read_text()
    assert 'command=playlist index 6' not in text and 'status=404' not in text
    assert 'shadow ' in text


def replay(c):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))
    ids = c['window_ids'][:]
    if case == 'converted':
        ids[0] = next(t['id'] for t in c['tracks'] if t['url'].endswith('/native-flac-96000-0.flac'))
    original = []

    def capture(rows):
        wait(lambda: 'row complete occurrence=1' in (c['base'] / 'bridge.log').read_text(), 10, 'first row')
        time.sleep(.6)
        with urlopen(rows[0]['uri'], timeout=10) as response:
            original.append(response.read())

    rows, before = leave(c, ids, capture)
    c['select_item'](0)
    s.notify_transport()
    with urlopen(Request(rows[0]['uri'], headers={'Range': 'bytes=32768-'}), timeout=15) as response:
        assert response.status == 206 and response.read() == original[0][32768:]
    with urlopen(rows[0]['uri'], timeout=10) as response:
        assert response.read() == original[0]
    wait(lambda: cli('mode ?', mac)[-1] == 'play' and cli('playlist index ?', mac)[-1] == '0', 5, 'row one')
    text = (c['base'] / 'bridge.log').read_text()
    form = 'packed' if case == 'packed' else 'fixed'
    assert f'pack={form} reason=' in text
    assert text.count('command=playlist index 0') == 1
    assert not [r for r in s.requests[before:] if r[0] in WRITES]
    if case == 'converted':
        assert text.count('decimation source=96000 target=48000') >= 2
    assert original[0][:4] == b'fLaC'
    print('PASS', case, 'identical from 32768 and zero, bytes', len(original[0]))


def refusal(c):
    cli, mac, wait, s = (c[k] for k in ('cli', 'mac', 'wait', 'sonos'))

    def refuse(rows, reason):
        try:
            urlopen(rows[3]['uri'], timeout=10)
            raise AssertionError('played an unverified row')
        except HTTPError as error:
            assert error.code == 404
        text = (c['base'] / 'bridge.log').read_text()
        assert text.count('queue return refused reason=' + reason) == 1
        return text

    def clear(rows):
        refuse(rows, 'foreign-source')
        cli('playlist clear', mac)

    rows, before = leave(c, c['window_ids'], away=clear)
    c['select_item'](3)
    s.notify_transport()
    c['proxy'].request_hook = lambda wire: b'' if b' status ' in wire else None
    refuse(rows, 'lms-unavailable')
    c['proxy'].request_hook = None
    text = refuse(rows, 'playlist-changed')
    assert 'command=playlist index' not in text and cli('mode ?', mac)[-1] == 'stop'
    assert not [r for r in s.requests[before:] if r[0] in WRITES]
    print('PASS foreign source, unavailable LMS and cleared playlist refused 404, no selection or speaker write')
    cli('playlistcontrol cmd:add track_id:' + ','.join(c['window_ids']), mac)
    wait(lambda: cli('playlist tracks ?', mac)[-1] == '8', 5, 'playlist restored')
    with urlopen(rows[3]['uri'], timeout=10) as response:
        assert response.read()[44:] == expected_wav(c['base'] / 'input-3.wav')[44:]


case = sys.argv[1] if len(sys.argv) > 1 else 'navigation'
scenario = {'navigation': run, 'clear': refusal}.get(case, replay)
form = {'navigation': 'wav', 'clear': 'wav', 'packed': 'flac-fixed-packed'}.get(case, 'flac-fixed')
os.environ['YENEY_QUEUE_PACKED_REAL_LMS'] = 'rows'
runpy.run_path(str(Path(__file__).with_name('real_lms_test.py')), init_globals={
    'exact_position_scenario': scenario, 'bridge_environment': {'YENEY_QUEUE_FORMAT': form, 'YENEY_QUEUE_PACING': 'off'}})
