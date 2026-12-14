# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise transport reply loss with the real LMS and a running speaker clock."""
import time


def intercept(s, action, case):
    # Lose the request or just its answer. Keep other SOAP traffic available.
    lost, dropped = [], []
    limit = 3 if case == 'three' else 1

    def before(name, args):
        if name == action and len(lost) < limit and case not in ('B1', 'B3', 'B5', 'B7', 'B9', 'patient'):
            return {}, '402' if case == 'fault' else None

    def drop(name, args):
        if case == 'patient' and lost and name == 'GetPositionInfo' and not dropped:
            dropped.append(name)
            return True
        if name == action and len(lost) < limit and case != 'fault':
            lost.append(time.monotonic())
            if case == 'changed':
                # A different controller selects another track during the lost Pause.
                s.position = dict(Track='2', TrackURI=s.items[1]['uri'], RelTime='00:00:00')
            return True
        return False

    s.before_action, s.drop_reply = before, drop
    return lost


def run(c, case):
    # Resume a paused room, move between loaded rows, scrub, or select at admission.
    s, cli, mac, wait = (c[k] for k in ('sonos', 'cli', 'mac', 'wait'))
    s.realtime = True
    load = 'playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:3])
    kind = (int(case[1:]) - 1) // 2 if case.startswith('B') else 1
    action = ['Play', 'Pause', 'Seek', 'Seek', 'SetAVTransportURI'][kind]
    if kind != 4:
        cli(load, mac)
        wait(lambda: len(c['items']()) == 3 and s.transport_state == 'PLAYING')
        if kind == 0:
            cli('pause 1', mac)
            wait(lambda: s.transport_state == 'PAUSED_PLAYBACK')
    path = c['base'] / 'bridge.log'
    offset, first, mark = len(path.read_text()), len(s.requests), len(c['proxy'].records)
    journal = lambda: path.read_text()[offset:]
    lost = intercept(s, action, case)
    cli(['pause 0', 'pause 1', 'playlist index 1', 'time 12', load][kind], mac)
    wait(lambda: 'end decision=fault' in journal() or lost and time.monotonic() > lost[-1] + (6 if case == 'patient' else 3),
         14, 'transport result')
    if 'end decision=fault' in journal():
        wait(lambda: cli('mode ?', mac)[-1] == 'stop', 5, 'LMS stopped')
        print(case, 'LMS stopped', flush=True)
    for line in journal().splitlines():
        if 'relay fault=' in line or 'end decision=fault' in line or 'unanswered' in line:
            print(line, flush=True)
    check(c, case, kind, action, s.requests[first:], mark, journal(), lost)


def check(c, case, kind, action, requests, mark, journal, lost):
    # Every missing status must lead to a patient read before any later write.
    s, mac, cli = (c[k] for k in ('sonos', 'mac', 'cli'))
    names = [r[0] for r in requests]
    sends = [i for i, name in enumerate(names) if name == action]
    if case == 'fault':
        assert len(sends) == 1 and 'reason=queue-soap-error action=Pause fault=402' in journal
        return print('PASS', case, 'answered 402 stopped LMS', flush=True)
    assert len(lost) == (3 if case == 'three' else 1)
    for i in sends[:len(lost)]:
        reads = names[i+1:i+5]
        if case == 'patient':
            assert reads.pop(0) == 'GetPositionInfo' and 'speaker answering' in journal
        assert reads[:3] == ['GetPositionInfo', 'GetMediaInfo', 'GetTransportInfo'], reads
    if case == 'three':
        assert len(sends) == 3 and 'reason=queue-transport-unanswered action=Pause count=3' in journal
        return print('PASS', case, 'three unanswered Pauses stopped LMS', flush=True)
    assert 'relay fault' not in journal and 'end decision=fault' not in journal and 'Stop' not in names
    assert not any(row['request'].startswith(mac + ' stop') for row in c['proxy'].records[mark:])
    assert len(sends) == (1 if case in ('B1', 'B3', 'B5', 'B7', 'B9', 'changed', 'patient') else 2), names
    assert requests[sends[0]][1] == requests[sends[-1]][1]
    paused = kind == 1 and case != 'changed'
    assert s.transport_state == ('PAUSED_PLAYBACK' if paused else 'PLAYING')
    assert cli('mode ?', mac)[-1] == ('pause' if paused else 'play')
    if case == 'changed':
        assert s.position['Track'] == '2' and cli('playlist index ?', mac)[-1] == '1'
        assert 'reason=speaker-nav command=playlist index 1' in journal and 'Seek' not in names
    if kind in (2, 3):
        check_seek(s, kind, requests[sends[-1]])
    assert s.uri == 'x-rincon-queue:RINCON_TEST#0'
    print('PASS', case, action, len(sends), s.transport_state, s.position['Track'], s.position['RelTime'], flush=True)


def check_seek(s, kind, request):
    # Compare against an independently advancing clock from the actual wire send.
    _, args, _, stamp = request
    track = kind == 2
    assert args['Unit'] == ('TRACK_NR' if track else 'REL_TIME')
    assert args['Target'] == ('2' if track else '00:00:12')
    assert s.position['Track'] == ('2' if track else '1')
    elapsed = time.monotonic() - stamp
    assert abs(s.position.milliseconds() / 1000 - (0 if track else 12) - elapsed) < .5
