# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Lost answers on an independently advancing queue with real LMS."""
import time


def reports(c, start):
    # Observe the actual wire value before LMS extrapolates it.
    return [(round((r['when']-start)*1000), int.from_bytes(bytes.fromhex(r['body'])[43:47], 'big'))
            for r in c['tap'].records if r.get('event') == 'STMt' and r['when'] >= start]


def mutations(c, mark):
    # Exclude player queries from the evidence of unsolicited commands.
    prefix = c['mac'] + ' '
    return [r['request'][len(prefix):] for r in c['proxy'].records[mark:]
            if r['request'].startswith(prefix) and not r['request'].endswith(' ?')
            and r['request'][len(prefix):].split()[0] in ('time', 'playlist', 'stop', 'play', 'pause')]


def read_case(c, action, journal, count=1):
    # Keep headers on the wire to distinguish an incomplete body from an absent status.
    s = c['sonos']
    mark, before = len(c['proxy'].records), s.position.milliseconds()
    first = len(s.requests)
    s.lose_answers(action, count)
    if action == 'Browse':
        c['cli']('playlistcontrol cmd:add track_id:' + c['window_ids'][2], c['mac'])
    c['wait'](lambda: 'decision=fault' in journal() or sum(r[0] == action for r in s.requests[first:]) > count,
              19, 'repeat ' + action)
    time.sleep(.5)
    names = [r[0] for r in s.requests[first:]]
    print(action, names, mutations(c, mark), s.transport_state, flush=True)
    assert 'decision=fault' not in journal() and 'Stop' not in names and not mutations(c, mark)
    assert s.transport_state == 'PLAYING' and s.position.milliseconds() > before
    assert names.count(action) > count and s.missed == count


def stop_case(c):
    # Suppress the operation as well as its reply to require a second send.
    s = c['sonos']
    s.lose_answers('Stop', 1)
    start = time.monotonic()
    c['cli']('stop', c['mac'])
    c['cli']('playlist clear', c['mac'])
    try:
        c['wait'](lambda: s.transport_state == 'STOPPED', 20, 'confirmed Stop')
    finally:
        print('Stop', len(s.actions('Stop')), s.transport_state, time.monotonic()-start, flush=True)
    assert s.missed == 1 and len(s.actions('Stop')) == 2


def change_case(c, journal):
    # Include the last report before fallback and both source transitions.
    s = c['sonos']
    start = time.monotonic()
    s.local_api.quiet_until = start+4
    c['wait'](lambda: 'position source=upnp' in journal(), 7, 'fallback')
    c['wait'](lambda: 'position source=websocket' in journal().split('position source=upnp')[-1],
              10, 'reconnected')
    time.sleep(2)
    values = reports(c, start)
    print('STAT', values, flush=True)
    assert values and max(a[1]-b[1] for a,b in zip(values, values[1:])) <= 30


def run(c, case):
    # Use one admission for each independent fault.
    s, cli, mac = c['sonos'], c['cli'], c['mac']
    s.realtime = True
    # Settings and discovery are observed only while acquiring ownership.
    admission = case in ('GetTransportSettings', 'GetCrossfadeMode', 'GetZoneGroupState', 'device-description')
    if admission:
        s.lose_answers(case, 1)
    first, mark = len(s.requests), len(c['proxy'].records)
    log = c['base'] / 'bridge.log'
    offset = len(log.read_text())
    cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:2]), mac)
    c['wait'](lambda: (len(c['items']()) == 2 and s.transport_state == 'PLAYING') or
              'decision=fault' in log.read_text()[offset:])
    if admission:
        evidence = log.read_text()[offset:]
        names = [r[0] for r in s.requests[first:]]
        print(case, names, s.transport_state, flush=True)
        assert s.missed == 1 and 'speaker silent action=' + case in evidence
        assert 'speaker answering' in evidence and 'decision=fault' not in evidence
        assert 'Stop' not in names and not mutations(c, mark) and s.transport_state == 'PLAYING'
        return
    time.sleep(6.95 if case == 'change' else 2)
    log = c['base'] / 'bridge.log'
    offset = len(log.read_text())
    journal = lambda: log.read_text()[offset:]
    try:
        if case == 'five':
            read_case(c, 'GetPositionInfo', journal, 5)
        elif case == 'Stop':
            stop_case(c)
        elif case == 'change':
            change_case(c, journal)
        else:
            read_case(c, case, journal)
    finally:
        for line in journal().splitlines():
            if any(k in line for k in ('decision=fault', 'speaker silent', 'position source=', 'cleanup failed')):
                print(line, flush=True)
