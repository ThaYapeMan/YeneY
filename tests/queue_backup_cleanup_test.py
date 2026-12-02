# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Saved Sonos playlist cleanup on the production bridge with a loopback speaker."""
import argparse
import copy
import json
from pathlib import Path
import statistics
import time

from queue_binary_test import Binary, HTTP

ROOM = 'Étude [Port] (west)'
EMPTY = 'ReorderTracksInSavedQueue'
DESTROY = 'DestroyObject'
WRITES = {EMPTY, DESTROY}
QUEUE = 'http://example.invalid/user-track'
OLDER = '2026-01-02 03:04'
LATEST = '2026-01-02 03:05'


def title(minute=OLDER, room='Study'):
    return f'Before YeneY ({room}) {minute}'


def seed(s, name, count=2, update=0):
    item = dict(id='SQ:'+str(s.next_id), title=name, date='2026-10-19T12:34:00Z', update=update)
    s.next_id += 1
    s.saved.append(item)
    s.saved_update += 1
    s.snapshots[item['id']] = [dict(uri=f'{QUEUE}/{i}') for i in range(count)]
    return item


def is_cleanup(r):
    action, args, service, _ = r
    return action in WRITES or (action == 'Browse' and service == 'ContentDirectory')


def cleanup_trace(h, since=0):
    with h.sonos.lock:
        return [(action, args.get('ObjectID'), args.get('BrowseFlag'))
                for action, args, service, stamp in h.sonos.requests[since:]
                if is_cleanup((action, args, service, stamp))]


def setup(h, mode):
    with h.sonos.lock:
        h.sonos.transport_state = mode
    h.sonos.notify_transport({'TransportState': mode})


def rest(h):
    setup(h, 'STOPPED')


def open_room(configure=lambda s: None, *, backup='1', binary=None, room='Study'):
    def configure_playing(s):
        s.transport_state = 'PLAYING'
        s.items = [dict(uri=QUEUE)]
        configure(s)
    h = Binary(rates=(44100,), seconds=8, backup=backup, binary=binary, room=room,
               configure_speaker=configure_playing)
    h.until(lambda: bool(getattr(h.sonos, 'callback', '')))
    h.state(1)
    h.until(lambda: len(h.packets('STMs')) == 1)
    return h


def status(h):
    room = h.sonos.room_name.encode().hex()
    return json.loads((h.base/f"stream-pacing-{room}.json").read_text())["playback"]

def stop(h):
    h.cli_mode = 'stop'
    h.lms.strm('q')
    h.until(lambda: not status(h)['owned'])
    rest(h)


def start(h, number):
    h.cli_mode = 'play'
    with h.sonos.lock:
        h.sonos.items = [dict(uri=QUEUE)]
        h.sonos.update += 1
    source = HTTP(h.bodies[0])
    h.sources.append(source)
    begun = time.monotonic()
    h.lms.strm('s', source, fmt='f', rate=44100)
    h.until(lambda: len(h.sonos.actions('Play')) == number)
    elapsed = (h.sonos.actions('Play')[-1][3] - begun) * 1000
    h.state(1)
    h.until(lambda: len(h.packets('STMs')) == number)
    return elapsed


def present(s, item):
    return item in s.saved


def takeovers(binary):
    h = open_room(binary=binary)
    s = h.sonos
    try:
        # Age fixture timestamps only after SaveQueue's verification completed.
        for n in (1, 2, 3):
            minute = f'2026-01-02 03:0{n}'
            with s.lock:
                saved = next(p for p in s.saved if p['id'] == s.last_save)
                saved['title'] = title(minute)
                s.saved_update += 1
            stop(h)
            h.until(lambda: len([p for p in s.saved if p['title'].startswith('Before YeneY (Study) ')]) == 1)
            assert saved in s.saved, s.saved
            if n < 3:
                start(h, n+1)
        assert len(s.actions('SaveQueue')) == 3
        print('T1 newest after three takeovers:', s.saved, cleanup_trace(h), flush=True)
    finally:
        h.close()


def decisions(binary):
    fixtures = {}
    def configure(s):
        def put(key, name, count=2, edit=None):
            p = fixtures[key] = seed(s, name, count)
            if edit:
                edit(s.snapshots[p['id']])
                p['update'] += 1
        put('rename', title(room=ROOM))
        put('app rename', title(room=ROOM))
        fixtures['app rename']['title'] = 'Keep this backup'
        put('added', title(room=ROOM), edit=lambda rows: rows.append(dict(uri='app:add')))
        put('removed', title(room=ROOM), count=3, edit=lambda rows: rows.pop())
        put('emptied', title(room=ROOM), edit=lambda rows: rows.clear())
        put('stale counter', title(room=ROOM))
        put('large', title(room=ROOM), count=2048)
        put('latest-a', title(LATEST, ROOM))
        put('latest-b', title(LATEST, ROOM))
        put('other', title(room='Étude [Port] (East)'))
        put('legacy', 'Before YeneY 2026-01-02 03:01')
        put('own', 'My playlist')
        put('near', title(room=ROOM) + ' ')
        put('bad minute', title('2026-01-02 03:99', ROOM))
        rename = fixtures['rename']['id']
        race = fixtures['stale counter']['id']
        def before(action, args):
            if action == 'Browse' and args.get('ObjectID') == rename:
                fixtures['rename']['title'] = 'My renamed playlist'
            if action == EMPTY and args['ObjectID'] == race:
                s.snapshots[race].append(dict(uri='app:race'))
                fixtures['stale counter']['update'] += 1
        s.before_action = before

    h = open_room(configure, binary=binary, room=ROOM)
    s = h.sonos
    old = copy.deepcopy(s.snapshots)
    try:
        with s.lock:
            current = next(p for p in s.saved if p['id'] == s.last_save)
            current['title'] = title(LATEST, ROOM)
        begin = len(s.requests)
        stop(h)
        h.until(lambda: not present(s, fixtures['large']))
        print('T2/T2b/T3/T4 decision commands:', cleanup_trace(h, begin), flush=True)
        for key in ('emptied', 'large'):
            assert not present(s, fixtures[key]), key
        for key in fixtures.keys() - {'emptied', 'large'}:
            p = fixtures[key]
            assert present(s, p), key
            assert s.snapshots[p['id']] == old[p['id']] + (
                [dict(uri='app:race')] if key == 'stale counter' else []), key
        assert fixtures['rename']['title'] == 'My renamed playlist'
        assert fixtures['app rename']['title'] == 'Keep this backup'
        commands = cleanup_trace(h, begin)
        for key in ('latest-a', 'latest-b', 'other', 'legacy', 'own', 'near', 'bad minute', 'app rename'):
            assert all(p != fixtures[key]['id'] for _, p, _ in commands), key
        large = next(r for r in s.actions(EMPTY) if r[1]['ObjectID'] == fixtures['large']['id'])
        assert len(large[1]['TrackList'].split(',')) == 2048
        log = (h.base/'bridge.log').read_text()
        assert 'fault=1028' in log and log.count('reason=tracks-changed-during-cleanup') == 1
        assert log.count('reason=tracks-changed\n') == 2 and log.count('reason=renamed') == 1
        print('T2/T2b/T3/T4 PASS, one request emptied 2048 tracks without a fixture limit', flush=True)
    finally:
        h.close()


def recover(binary, action, flag, outcome):
    candidate = {}
    armed = False
    fired = False
    def configure(s):
        candidate.update(seed(s, title()))
        def match(a, args):
            return a == action and (a != 'Browse' or (args.get('BrowseFlag') == flag and (
                args['ObjectID'] == ('SQ:' if flag == 'listing' else candidate['id']))))
        def before(a, args):
            nonlocal fired
            if armed and not fired and match(a, args) and outcome != 'lost-applied':
                fired = True
                return {}, '800'
        def drop(a, args):
            nonlocal fired
            if armed and match(a, args) and (outcome == 'lost-applied' and not fired or
                                            outcome == 'lost-no-effect' and fired):
                fired = True
                s.drop_reply = lambda *_: False
                return True
            return False
        # The listing uses BrowseDirectChildren against SQ:.
        if flag == 'listing':
            def match(a, args):
                return a == 'Browse' and args.get('ObjectID') == 'SQ:'
        s.before_action = before
        s.drop_reply = drop
    h = open_room(configure, binary=binary)
    s = h.sonos
    try:
        begin = len(s.requests)
        armed = True
        stop(h)
        h.until(lambda: 'queue backup cleanup deferred:' in (h.base/'bridge.log').read_text(), 6)
        assert fired and h.proc.poll() is None
        first = cleanup_trace(h, begin)
        # A redundant stop while idle stays in the same rest.
        h.lms.strm('q')
        time.sleep(.25)
        assert cleanup_trace(h, begin) == first
        start(h, 2)
        assert h.commands.count('stop') == 0
        begin = len(s.requests)
        stop(h)
        h.until(lambda: all(p['id'] != candidate['id'] for p in s.saved) and
                bool(cleanup_trace(h, begin)))
        time.sleep(.15)
        second = cleanup_trace(h, begin)
        assert second[0] == ('Browse', 'SQ:', 'BrowseDirectChildren')
        if outcome == 'lost-applied' and action in WRITES:
            assert all(a != EMPTY or p != candidate['id'] for a, p, _ in second)
            if action == DESTROY:
                assert all(p != candidate['id'] for _, p, _ in second)
        else:
            assert (DESTROY, candidate['id'], None) in second
        assert not h.packets('STMn')
        print('T5', action, flag, outcome, 'first', first, 'next rest', second, flush=True)
    finally:
        h.close()


def comparisons(binary, baseline):
    def commands(path, backup):
        h = open_room(binary=path, backup=backup)
        try:
            s = h.sonos
            start_at = next(i for i, r in enumerate(s.requests) if r[0] == 'Browse' and r[2] == 'Queue')
            end_at = next(i for i, r in enumerate(s.requests) if r[0] == 'Play')
            first = [(a, service, args.get('ObjectID'), args.get('BrowseFlag'))
                     for a, args, service, _ in s.requests[start_at:end_at+1]]
            begin = len(s.requests)
            stop(h)
            time.sleep(.3)
            after = [(a, service, args.get('ObjectID'), args.get('BrowseFlag'))
                     for a, args, service, _ in s.requests[begin:]]
            if backup == '0':
                assert not cleanup_trace(h), cleanup_trace(h)
            return first, after
        finally:
            h.close()
    old_off, new_off = commands(baseline, '0'), commands(binary, '0')
    print('T7 origin/main:', old_off, 'candidate:', new_off, flush=True)
    assert old_off == new_off
    old_on, new_on = commands(baseline, '1')[0], commands(binary, '1')[0]
    print('T8 origin/main:', old_on, 'candidate:', new_on, flush=True)
    assert old_on == new_on


def timing(binary, repeats):
    elapsed = {key: [] for key in ('baseline', EMPTY, DESTROY)}
    for _ in range(repeats):
        for action in elapsed:
            active = False
            dropped = False
            def configure(s):
                seed(s, title(), count=0 if action == DESTROY else 2)
                def drop(a, _):
                    nonlocal dropped
                    if active and not dropped and a == action:
                        dropped = True
                        return True
                    return False
                s.drop_reply = drop
            h = open_room(configure, binary=binary)
            try:
                begin = len(h.sonos.requests)
                active = True
                stop(h)
                h.until(lambda: dropped if action in WRITES else
                        any(a == DESTROY for a, _, _ in cleanup_trace(h, begin)))
                ms = start(h, 2)
                assert 'queue backup cleanup deferred:' not in (h.base/'bridge.log').read_text()
                elapsed[action].append(ms)
                print(f'T6 {action} {ms:.3f} ms', flush=True)
            finally:
                h.close()
    baseline = elapsed['baseline']
    spread = max(baseline)-min(baseline)
    for action, values in elapsed.items():
        median = statistics.median(values)
        print(f'T6 {action} min={min(values):.3f} median={median:.3f} max={max(values):.3f} ms', flush=True)
        assert abs(median-statistics.median(baseline)) <= spread


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--case', choices=['takeovers', 'decisions', 'recover', 'comparisons', 'timing'])
    parser.add_argument('--repeats', type=int, default=7)
    args = parser.parse_args()
    if args.case in (None, 'takeovers'):
        takeovers(args.binary)
    if args.case in (None, 'decisions'):
        decisions(args.binary)
    if args.case in (None, 'recover'):
        for action, flag in [('Browse', 'listing'), ('Browse', 'BrowseDirectChildren'),
                             ('Browse', 'BrowseMetadata'), (EMPTY, ''), (DESTROY, '')]:
            outcomes = ['fault', 'lost-no-effect']
            if action in WRITES:
                outcomes.append('lost-applied')
            for outcome in outcomes:
                recover(args.binary, action, flag, outcome)
    if args.case == 'comparisons':
        comparisons(args.binary, args.baseline)
    if args.case == 'timing':
        timing(args.binary, args.repeats)


if __name__ == '__main__':
    main()
