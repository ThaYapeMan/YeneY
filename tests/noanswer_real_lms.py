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
    first, second = [entry[3] for entry in s.actions('Stop')]
    reads = [r[0] for r in s.requests if first < r[3] < second]
    assert reads[:3] == ['GetPositionInfo', 'GetMediaInfo', 'GetTransportInfo'], reads


def clock_evidence(c, start, switches):
    # The fixture advances at unit rate throughout this case. Timestamp each wire report
    # against that same clock, without using the bridge's fitted position as truth.
    s = c['sonos']
    truth = s.position.milliseconds() - 1000*(time.monotonic()-start)
    values = reports(c, start)
    assert len(values) >= 3 and s.transport_state == 'PLAYING'
    print('STAT', values, flush=True)
    for name, when in switches:
        offset = round(1000*(when-start))
        samples = [(t, v, round(v-truth-t)) for t,v in values if offset-1500 <= t <= offset+2000]
        print('source', name, offset, samples, flush=True)
        assert any(t >= offset and abs(error) <= 500 for t,v,error in samples), samples
    assert max(a[1]-b[1] for a,b in zip(values, values[1:])) <= 30, values


def change_case(c, case, journal):
    # Capture both edges or start with an unavailable WebSocket and measure recovery alone.
    api = c['sonos'].local_api
    start = time.monotonic()
    switches = []
    if case != 'reconnect':
        api.quiet_until = start+4
        c['wait'](lambda: 'position source=upnp' in journal(), 7, 'fallback')
        switches.append(('upnp', time.monotonic()))
    else:
        api.quiet_until = 0
    c['wait'](lambda: 'position source=websocket' in journal().split('position source=upnp')[-1],
              10, 'reconnected')
    switches.append(('websocket', time.monotonic()))
    time.sleep(2)
    clock_evidence(c, start, switches)


def run(c, case):
    if case.startswith('loss-'):
        from read_loss_real_lms import soak
        return soak(c, case)
    # Use one admission for each independent fault.
    s, cli, mac = c['sonos'], c['cli'], c['mac']
    s.realtime = True
    if case == 'reconnect':
        s.local_api.quiet_until = float('inf')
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
    time.sleep({'change': 6.95, 'early': 1.95, 'reconnect': 4}.get(case, 2))
    log = c['base'] / 'bridge.log'
    offset = len(log.read_text())
    journal = lambda: log.read_text()[offset:]
    try:
        if case == 'reconnect-drag':
            return reconnect_drag(c, journal)
        if case in ('stop-offline', 'lost-restore', 'lost-remove', 'three-stops'):
            more_cleanup(c, case, journal)
        elif case in ('return', 'closing', 'applied', 'refusal', 'preflight'):
            release_case(c, case, journal)
        elif case == 'five':
            read_case(c, 'GetPositionInfo', journal, 5)
        elif case == 'Stop':
            stop_case(c)
        elif case in ('change', 'early', 'reconnect'):
            change_case(c, case, journal)
        else:
            read_case(c, case, journal)
    finally:
        for line in journal().splitlines():
            if any(k in line for k in ('decision=fault', 'speaker silent', 'position source=', 'cleanup failed')):
                print(line, flush=True)


def release_case(c, case, journal):
    # Distinguish a lost reply from a lost operation, including ordered shutdown.
    s, cli, mac, wait = (c[k] for k in ('sonos', 'cli', 'mac', 'wait'))
    start = time.monotonic()
    if case == 'return':
        s.silence(25, 'all')
        wait(lambda: 'reason=speaker-unreachable' in journal(), 22, 'silence rule')
        wait(lambda: cli('mode ?', mac)[-1] == 'stop', 3, 'LMS stopped')
        assert journal().count('queue end decision=fault ') == 1
        assert not s.actions('Stop')
        wait(lambda: s.transport_state == 'STOPPED', 17, 'open Stop after return')
        time.sleep(2)
        assert len(s.actions('Stop')) == 1
    elif case == 'closing':
        s.lose_answers('Stop', 1)
        c['bridge'].terminate()
        assert c['bridge'].wait(timeout=8) == 0
        assert journal().count('yeney: main joined player') == 1
        assert len(s.actions('Stop')) == 2
    else:
        if case == 'applied':
            s.drop_reply = lambda name, args: name == 'Stop'
        elif case == 'refusal':
            s.stop_fault = '500'
        elif case == 'preflight':
            s.lose_answers('GetMediaInfo', 1)
        cli('stop', mac)
        cli('playlist clear', mac)
        wait(lambda: not c['items'](), 12, 'cleanup continued')
        assert len(s.actions('Stop')) == 1
        if case == 'refusal':
            assert 'cleanup failed' in journal()
            return
    print(case, 'seconds', time.monotonic()-start, 'Stop', len(s.actions('Stop')), s.transport_state, flush=True)
    assert s.transport_state == 'STOPPED'


def more_cleanup(c, case, journal):
    # Lose the request and its reply to require evidence before any repeat.
    s, cli, mac, wait = (c[k] for k in ('sonos', 'cli', 'mac', 'wait'))
    if case == 'stop-offline':
        s.silence(25, 'all')
    else:
        action = {'lost-restore': 'SetCrossfadeMode', 'lost-remove': 'RemoveTrackRangeFromQueue',
                  'three-stops': 'Stop'}[case]
        s.lose_answers(action, 3 if case == 'three-stops' else 1)
    first = len(s.requests)
    cli('stop', mac)
    cli('playlist clear', mac)
    if case == 'stop-offline':
        wait(lambda: 'open Stop awaiting speaker' in journal(), 23, 'deferred release')
        assert not s.actions('Stop')
        time.sleep(max(0, s.silent_until-time.monotonic()))
        s.notify_transport()
    wait(lambda: not c['items']() and s.crossfade, 18, 'release rows and crossfade')
    names = [r[0] for r in s.requests[first:]]
    print(case, names, s.transport_state, flush=True)
    assert names.count('Stop') == (3 if case == 'three-stops' else 1)
    if case in ('lost-restore', 'lost-remove'):
        assert names.count(action) == 2
    if case != 'three-stops':
        assert s.transport_state == 'STOPPED'
    else:
        assert 'queue-transport-unanswered action=Stop count=3' in journal()


def reconnect_drag(c, journal):
    # A same-row rewind below the LMS start offset still needs one I5 command
    # when the first fitted observation is the one that sees the new position.
    from timing_room_real_lms import app_position
    s, wait = c['sonos'], c['wait']
    api = s.local_api
    c['cli']('time 12', c['mac'])
    wait(lambda: s.position.milliseconds() >= 14000, 12, 'seek offset')
    api.quiet_until = time.monotonic()+3.2
    wait(lambda: 'position source=upnp' in journal(), 6, 'coarse clock')
    n = len(api.handshakes)
    wait(lambda: len(api.handshakes)>n, 10, 'new connection')
    app_position(s, 4)
    time.sleep(5)
    print([l for l in journal().splitlines() if any(k in l for k in
           ('position source=', 'speaker-seek ', 'reason=speaker-rewind'))], flush=True)
    assert journal().count('reason=speaker-rewind command=time ') == 1
    assert len([r for r in s.actions('Seek') if r[1]['Unit']=='REL_TIME']) == 1
