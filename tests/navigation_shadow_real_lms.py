# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise the room's passive record with real LMS and a loopback renderer."""
from pathlib import Path
import re
import runpy

from queue_sonos_fake import FiniteDeviceAudio


def play_three(c):
    ids = [next(row['id'] for row in c['tracks'] if row.get('url', '').endswith(
        f'/native-flac-96000-{i}.flac')) for i in range(4)]
    speaker = c['sonos']
    model = FiniteDeviceAudio(speaker, progressive=True, prefetch=False)
    speaker.device_audio = model
    try:
        model.start()
        c['cli']('playlistcontrol cmd:load track_id:' + ','.join(ids), c['mac'])
        c['wait'](lambda: len(model.audio) > 9 * 48000 * 6, 30, 'one second into third track')
        assert speaker.position['TrackURI'] == c['items']()[2]['uri']
        assert not speaker.errors, speaker.errors
    finally:
        model.close()
        del speaker.device_audio


def run(c):
    cli, mac, wait, speaker = (c[key] for key in ('cli', 'mac', 'wait', 'sonos'))
    log = c['base'] / 'bridge.log'
    play_three(c)
    c['select_item'](3)
    wait(lambda: int(cli('playlist index ?', mac)[-1]) == 3, 10, 'Next reaches LMS')
    wait(lambda: 'to_index=3 action=' in log.read_text(), 10, 'Next committed')
    cli('playlist index 0', mac)
    wait(lambda: speaker.position['TrackURI'] == c['items']()[0]['uri'], 10, 'jump to first row')
    wait(lambda: 'to_index=0 action=' in log.read_text(), 10, 'jump committed')
    wait(lambda: 'field=CurrentTrack old="4" new="1"' in log.read_text(), 10, 'room observed jump')
    mark = log.stat().st_size
    cli('stop', mac)
    wait(lambda: speaker.transport_state == 'STOPPED', 10, 'speaker stop')
    wait(lambda: 'shadow totals ' in log.read_bytes()[mark:].decode(), 10, 'stop totals')
    last = log.read_text().split('shadow totals ')[-1].splitlines()[0]
    counts = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', last)}
    assert counts['reports'] == sum(counts[k] for k in ('echo', 'natural', 'news', 'unclear')), last
    # Two boundaries, possibly also Next into an already prepared follower.
    assert 2 <= counts['natural'] <= 3, last
    # Initial row and Play, then the return to row one. Next into a
    # prepared follower is not guaranteed to elicit a separate LMS reply.
    assert counts['echo'] >= 3, last
    text = log.read_text()
    starts = text.count('queue path=relay ')
    resumes = text.count('queue command strm u')
    # Five row arrivals, one transition to playing, initial flush and final stop.
    assert counts['reports'] == starts + resumes + 8, (starts, resumes, last)
    assert counts['news'] >= 3, last  # load, jump and stop
    print('PASS navigation shadow three tracks, Next, LMS jump and stop', last)


runpy.run_path(str(Path(__file__).with_name('real_lms_test.py')), init_globals={'exact_position_scenario': run})
