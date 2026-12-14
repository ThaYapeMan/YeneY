# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Keep playing across an ambiguous queue mutation on the loopback renderer."""
from contextlib import closing
import time

from queue_sonos_fake import request
from served_queue_audio import RowReader

ADD = 'AddURIToQueue'
BATCH = 'AddMultipleURIsToQueue'
REMOVE = 'RemoveTrackRangeFromQueue'


def intercept(speaker, action, applied, count, patient):
    # Skip execution for a lost request, or lose only the response after execution.
    # The third attempt can succeed even though all three replies disappear.
    apply_after = 2 if applied and count == 3 else 0 if applied else count
    misses = []
    dropped_read = False

    def before(name, args):
        if name == action and len(misses) < count and len(misses) < apply_after:
            return {}, None

    def drop(name, args):
        nonlocal dropped_read
        if patient and misses and name == 'Browse' and not dropped_read:
            dropped_read = True
            return True
        if name == action and len(misses) < count:
            misses.append(time.monotonic())
            return True
        return False

    speaker.before_action = before
    speaker.drop_reply = drop
    return misses


def exercise(c, case, uri, change, titles, misses, journal):
    # Consume the same HTTP response at playback speed across the entire timeout.
    connection, response = request(uri)
    with closing(connection), closing(response):
        reader = RowReader(response)
        chunk = reader.header.rate * 6 // 10
        assert len(reader.read_pcm(chunk)) == chunk
        c['cli'](change, c['mac'])
        start = time.monotonic()
        for tick in range(100):
            if 'end decision=fault' in journal():
                c['wait'](lambda: c['cli']('mode ?', c['mac'])[-1] == 'stop', 4, 'LMS stopped')
                print('LMS stopped', flush=True)
                break
            pcm = reader.read_pcm(chunk)
            assert len(pcm) == chunk and any(pcm)
            deadline = start + (tick + 1) / 10
            assert time.monotonic() <= deadline, 'audio underrun'
            time.sleep(deadline - time.monotonic())
            if misses and time.monotonic() > misses[-1] + 2.5 and [i['metadata']['title'] for i in c['items']()] == titles:
                break
        else:
            raise AssertionError('queue did not converge')
        print(case, 'audio chunks', tick + 1, flush=True)


def run(c, case):
    # Use distinct LMS rows and edit only the tail, leaving the playing URI anchored.
    s, cli, mac, items = (c[k] for k in ('sonos', 'cli', 'mac', 'items'))
    s.realtime = True
    s.reject_batches = case not in ('batch-applied', 'batch-missed')
    ids = [next(t['id'] for t in c['tracks'] if t['url'].endswith(f'/{i}.flac')) for i in range(4)]
    cli('playlistcontrol cmd:load track_id:' + ','.join(ids[:2]), mac)
    c['wait'](lambda: len(items()) == 2 and s.transport_state == 'PLAYING')
    uri = items()[0]['uri']
    action = REMOVE if case in ('A3', 'A4') else ADD if s.reject_batches else BATCH
    size = 1 if action == REMOVE else 3 if action == ADD else 4
    titles = [f'Title & {i}' for i in range(size)]
    change = 'playlist delete 1' if size == 1 else 'playlistcontrol cmd:add track_id:' + ','.join(ids[2:size])
    log = c['base'] / 'bridge.log'
    offset, first, mark = len(log.read_text()), len(s.requests), len(c['proxy'].records)
    journal = lambda: log.read_text()[offset:]
    applied = case in ('A1', 'A3', 'batch-applied', 'third')
    if case == 'fault':
        s.fail_add = True
    misses = intercept(s, action, applied, {'third': 3, 'three': 3, 'fault': 0}.get(case, 1), case == 'patient')
    try:
        exercise(c, case, uri, change, titles, misses, journal)
    finally:
        for line in journal().splitlines():
            if 'relay fault=' in line or 'end decision=fault' in line or 'unanswered' in line:
                print(line, flush=True)
    requests = s.requests[first:]
    if case in ('three', 'fault'):
        return check_stop(case, requests, journal())
    check_playing(c, case, requests, mark, uri, titles, journal(), action, applied, misses)


def check_stop(case, requests, journal):
    # A real refusal is terminal immediately. Each lost request needs new evidence.
    expected = 3 if case == 'three' else 1
    reason = ('queue-edit-unanswered action=AddURIToQueue count=3' if case == 'three'
              else 'queue-soap-error action=AddURIToQueue fault=402')
    assert journal.count('end decision=fault') == 1 and 'reason=' + reason in journal
    attempts = [i for i, row in enumerate(requests) if row[0] == ADD]
    assert len(attempts) == expected
    for a, b in zip(attempts, attempts[1:]):
        assert requests[a][1] == requests[b][1]
        assert any(name == 'Browse' and service == 'Queue' for name, _, service, _ in requests[a+1:b])
    print('PASS', case, reason, flush=True)


def check_playing(c, case, requests, mark, uri, titles, journal, action, applied, misses):
    # Check every wire edit and both controllers, including the complete ordered playlist.
    s, cli, mac, items = (c[k] for k in ('sonos', 'cli', 'mac', 'items'))
    assert len(misses) == (3 if case == 'third' else 1)
    assert 'relay fault' not in journal and 'end decision=fault' not in journal
    names = [name for name, *_ in requests]
    assert not {'Stop', 'Pause'}.intersection(names)
    assert not any(row['request'].startswith((mac + ' stop', mac + ' pause')) for row in c['proxy'].records[mark:])
    assert s.transport_state == 'PLAYING' and s.position['TrackURI'] == uri and cli('mode ?', mac)[-1] == 'play'
    assert [i['metadata']['title'] for i in items()] == titles
    assert int(cli('playlist tracks ?', mac)[-1]) == len(titles)
    assert names.count(action) == (len(misses) if applied else 2), names
    edits = [i for i, name in enumerate(names) if name in (ADD, BATCH, REMOVE)]
    assert len(edits) == names.count(action)
    between = requests[edits[0]+1:edits[1] if len(edits) > 1 else None]
    browses = sum(name == 'Browse' and service == 'Queue' for name, _, service, _ in between)
    assert browses >= (2 if case == 'patient' else 1)
    if case == 'patient':
        assert 'queue speaker silent' in journal and 'queue speaker answering' in journal
    assert [cli(f'playlist title {i} ?', mac)[-1] for i in range(len(titles))] == titles
    print('PASS', case, action, len(edits), titles, flush=True)
