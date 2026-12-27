# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""A complete row outlives the producer that LMS restarts on a seek."""
import hashlib
import os
import subprocess
import sys
import time

from seek_decisions import assert_moves
from exact_position.fixture import wait_fast, with_fixture
from queue_sonos_fake import request
from repeat_real_lms import boundary, writes
from served_queue_audio import RowHeader
from timing_room_real_lms import query_clock

# The default MP4 muxer puts mdat first (LMS mp4x). Fast start gives mp4.
formats = {
    'flac': ('0.flac', []),
    # Exercise both converted streams and PCM with no landed frame.
    # LMS needs an audio page before the fractional seek point.
    'vorbis': ('full.ogg', ['-c:a', 'libvorbis', '-page_duration', '400000']),
    'opus': ('full.opus', ['-c:a', 'libopus']),
    'wav': ('full.wav', ['-c:a', 'pcm_s16le']),
    'oggflac': ('full.ogf', ['-c:a', 'flac', '-f', 'ogg']),
    # Use a whole number of AAC frames so ADTS needs no trailing padding.
    'aac': ('full.aac', ['-ar', '48000', '-c:a', 'aac']),
    'wavpack': ('full.wv', ['-c:a', 'wavpack']),
    # Leave a two-second gap for the promised tail.
    # A valid trim range need not come from a recognized encoder.
    'short-xing': ('xing.mp3', ['-af', 'atrim=end_sample=969696', '-b:a', '192k']),
    'short-mp3': ('short.mp3', ['-af', 'atrim=end_sample=969696', '-b:a', '192k']),
    'mp3': ('full.mp3', ['-b:a', '192k']),
    'aiff': ('full.aif', ['-c:a', 'pcm_s24be']),
    'mp4': ('fast.m4a', ['-c:a', 'aac', '-movflags', '+faststart']),
    'mp4x': ('full.m4a', ['-c:a', 'aac']),
}


def prepare(base, kind):
    name, options = formats[kind]
    if options:
        subprocess.run(['ffmpeg', '-v', 'error', '-i', str(base/'input-0.wav'), *options,
                        '-metadata', 'title=Title & 0', '-metadata', 'album=Album & fixture',
                        str(base/'library'/name)], check=True)
    if kind in ('short-mp3', 'short-xing'):
        overstate(base/'library'/name, kind)
    if kind == 'aiff':
        # Exercise LMS's FLAC conversion, including a new STREAMINFO on seek.
        with (base/'prefs/server.prefs').open('a') as prefs:
            prefs.write('disabledformats:\n  - aif-pcm-*-*\n  - aif-aif-*-*\n')


def overstate(path, kind):
    # The source is shorter by 77 whole MPEG frames. Keep the packets
    # intact and restore only the original 24-second length promise.
    data = bytearray(path.read_bytes())
    mark = max(data.find(b'Info'), data.find(b'Xing'))
    assert mark >= 0 and data[mark + 7] & 1
    count = int.from_bytes(data[mark + 8:mark + 12], 'big')
    data[mark + 8:mark + 12] = (count + 77).to_bytes(4, 'big')
    if kind == 'short-xing':
        # Leave every trim field intact but remove the seek-origin proof.
        encoder = data.index(b'Lavc', mark)
        data[encoder:encoder+4] = b'Test'
    path.write_bytes(data)


def short_mp3(c):
    # The speaker can fetch the same immutable bytes before and during
    # the padded tail. Only the natural successor may change the address.
    s = c['sonos']
    uri = start_rows(c)
    log = c['base']/'bridge.log'
    wait_fast(lambda: 'row complete occurrence=1 ' in log.read_text(), 'padded first row', 10)
    mark = len(s.requests)
    digest = file_digest(uri)
    time.sleep(max(0, 22.2 - s.position.milliseconds()/1000))
    assert s.position['TrackURI'] == uri and s.transport_state == 'PLAYING'
    assert file_digest(uri) == digest
    natural_change(c)
    text = log.read_text()
    lines = [line for line in text.splitlines() if 'Xing short ' in line]
    assert len(lines) == 1, lines
    counts = dict(word.split('=') for word in lines[0].split() if '=' in word)
    assert int(counts['promised']) == 24 * 44100
    assert int(counts['actual']) + int(counts['silence']) == 24 * 44100
    assert int(counts['silence']) > 44100
    assert 'stream error:' not in text and 'relay fault=' not in text
    assert not s.actions('Stop') and not writes(s, mark)
    print('PASS immutable short MP3 into successor', lines[0], flush=True)


def file_digest(uri):
    # The imitation has no TrackDuration field. Read the actual media header.
    conn, response = request(uri)
    try:
        assert response.status == 200
        header = RowHeader.read(response)
        assert header.samples == header.rate * 24, (header.samples, header.rate)
        return hashlib.sha256(header.wire + response.read()).hexdigest()
    finally:
        response.close()
        conn.close()


def start_rows(c):
    # Both scenarios need the same generated track and a real successor.
    kind = os.environ['YENEY_FULL_ROW']
    s = c['sonos']
    s.realtime = True
    cli = lambda text: c['cli'](text, c['mac'])
    name = formats[kind][0]
    first = next(t['id'] for t in c['tracks'] if t['url'].endswith('/' + name))
    cli('playlist repeat 0')
    cli('playlistcontrol cmd:load track_id:' + first + ',' + c['ids'][2])
    wait_fast(lambda: len(c['items']()) == 2 and s.transport_state == 'PLAYING', 'playing', 12)
    return s.position['TrackURI']


def replaced(c):
    # A mixed row cannot satisfy the plain-file promise. Reconcile long
    # enough to catch a repeated fallback while its successor is prepared.
    cli = lambda text: c['cli'](text, c['mac'])
    cli('playerpref transitionType 1')
    cli('playerpref transitionDuration 2')
    uri = start_rows(c)
    log = c['base']/'bridge.log'
    wait_fast(lambda: 'row complete occurrence=1 ' in log.read_text(), 'sealed mixed row', 8)
    time.sleep(.8)
    cli('time 12')
    time.sleep(2)
    assert c['sonos'].position['TrackURI'] != uri
    assert_moves(c['base'], [(12, 'replaced')])
    print('PASS replaced row', os.environ['YENEY_FULL_ROW'], flush=True)


def natural_change(c):
    s = c['sonos']
    mark = len(s.requests)
    cli = lambda text: c['cli'](text, c['mac'])
    # Prefetch a real successor prefix, then let the playing clock reach EOF.
    time.sleep(max(0, 21 - s.position.milliseconds()/1000))
    s.prefetch_row(2)
    count = len(c['packets']('STMs'))
    time.sleep(max(0, 24 - s.position.milliseconds()/1000))
    assert s.transport_state == 'PLAYING' and s.position['Track'] == '1'
    assert len(c['packets']('STMs')) == count
    s.local_api.buffering_seconds = 0
    s.finish_row()
    time.sleep(2)
    _, lms, speaker, held = query_clock(c)
    starts = len(c['packets']('STMs')) - count
    print(os.environ['YENEY_FULL_ROW'], 'next LMS_ms', round(lms), 'speaker_ms', round(speaker), 'starts', starts, flush=True)
    assert starts == 1 and not held and abs(lms - speaker) <= 30
    assert cli('playlist index ?')[-1] == '1' and s.position['Track'] == '2'
    assert not writes(s, mark) and not s.errors


def control_move(c, uri, target):
    # Include the command round trip in the two-second observation.
    s = c['sonos']
    mark = len(s.requests)
    start = time.monotonic()
    c['cli']('time ' + str(target), c['mac'])
    time.sleep(max(0, start + 2 - time.monotonic()))
    _, lms, speaker, held = query_clock(c)
    actions = writes(s, mark)
    print('move', target, round(lms), round(speaker), actions, flush=True)
    assert actions == ['Seek'] and s.position['TrackURI'] == uri
    assert s.actions('Seek')[-1][1]['Unit'] == 'REL_TIME'
    assert not held and abs(lms - speaker) <= 30
    assert int(target) * 1000 <= speaker < int(target) * 1000 + 3000


def transport(c):
    # Exercise selection in both directions after resuming the moved row.
    s = c['sonos']
    cli = lambda text: c['cli'](text, c['mac'])
    cli('pause 1')
    wait_fast(lambda: s.transport_state == 'PAUSED_PLAYBACK', 'pause')
    time.sleep(.8)
    cli('pause 0')
    wait_fast(lambda: s.transport_state == 'PLAYING', 'resume')
    time.sleep(1)
    for step, row in [('+1', '2'), ('-1', '1')]:
        count = len(c['packets']('STMs'))
        mark = len(s.requests)
        cli('playlist index ' + step)
        wait_fast(lambda: s.position['Track'] == row, 'navigation ' + step, 8)
        time.sleep(1)
        assert cli('playlist index ?')[-1] == str(int(row) - 1)
        assert len(c['packets']('STMs')) == count + 1
        assert writes(s, mark) == ['Seek'], writes(s, mark)


def controls(c):
    # Keep one address across repeated producer changes, including a
    # fractional rewind and an uninterrupted final stretch to the next row.
    s = c['sonos']
    uri = start_rows(c)
    log = c['base']/'bridge.log'
    wait_fast(lambda: 'row complete occurrence=1 ' in log.read_text(), 'complete', 10)
    time.sleep(.8)
    targets = (12, 17, 5, .6, 20, 8)
    for target in targets:
        control_move(c, uri, target)
    transport(c)
    for repeat, mode, row in [(1, 'REPEAT_ONE', 1), (2, 'REPEAT_ALL', 2)]:
        c['cli']('playlist repeat ' + str(repeat), c['mac'])
        wait_fast(lambda: s.play_mode == mode, mode, 5)
        control_move(c, uri, 15)
        # Reach the prefetch point on the moving clock so the fake does not
        # inject a second forward seek just before testing the repeat.
        time.sleep(max(0, 21 - s.position.milliseconds()/1000))
        boundary(c, row)
    boundary(c, 1)
    control_move(c, uri, 20)
    natural_change(c)
    assert_moves(c['base'], [(target, 'kept') for target in (*targets, 15, 15, 20)])
    print('PASS controls', os.environ['YENEY_FULL_ROW'], flush=True)


def run(c):
    # Check the immutable audio across a move and through the next start.
    kind = os.environ['YENEY_FULL_ROW']
    s = c['sonos']
    cli = lambda text: c['cli'](text, c['mac'])
    uri = start_rows(c)
    log = c['base']/'bridge.log'
    wait_fast(lambda: 'row complete occurrence=1 ' in log.read_text(), 'sealed first row', 8)
    before = file_digest(uri)
    time.sleep(1)
    mark = len(s.requests)
    start = time.monotonic()
    cli('time 12')
    time.sleep(max(0, start + 2 - time.monotonic()))
    _, lms, speaker, held = query_clock(c)
    actions = writes(s, mark)
    duration = c['items']()[0]['resource']['duration']
    print(kind, 'LMS_ms', round(lms), 'speaker_ms', round(speaker), 'RelTime', s.position['RelTime'],
          'TrackDuration', duration, 'writes', actions, flush=True)
    assert duration == '0:00:24' and s.position['RelTime'] == '00:00:13'
    assert actions == ['Seek'] and s.position['TrackURI'] == uri
    seek = s.actions('Seek')[-1][1]
    assert seek['Unit'] == 'REL_TIME' and seek['Target'].endswith(':00:12')
    assert not held and 13000 <= speaker < 15000 and abs(lms - speaker) <= 30
    assert file_digest(uri) == before
    assert s.position.milliseconds() < 21000
    lines = log.read_text().splitlines()
    if kind != 'flac':
        assert sum('queue seek comparison ' in line for line in lines) == 1
    natural_change(c)
    assert writes(s, mark) == ['Seek']
    # Include any later reconciliation up to the natural row change.
    assert_moves(c['base'], [(12, 'kept')])
    for line in log.read_text().splitlines():
        if 'queue seek ' in line or 'queue window seek ' in line:
            print(line)
    print('PASS complete row', kind, flush=True)


if __name__ == '__main__':
    os.environ.update(YENEY_FULL_ROW=sys.argv[1], YENEY_FAKE_WEBSOCKET='1',
                      YENEY_POSITION_SOURCE='websocket')
    # Mixed rows need WAV output. Native FLAC fallback uses hires-controls.
    if sys.argv[1] in ('short-mp3', 'short-xing'):
        with_fixture(short_mp3, bridge_environment={'YENEY_QUEUE_PACING': 'off'})
    elif sys.argv[2:] == ['replaced']:
        with_fixture(replaced, bridge_environment={'YENEY_QUEUE_FORMAT': 'wav'})
    elif sys.argv[2:] == ['controls']:
        with_fixture(controls)
    else:
        # Read both copies without pacing a second download past the boundary.
        with_fixture(run, bridge_environment={'YENEY_QUEUE_PACING': 'off'})
