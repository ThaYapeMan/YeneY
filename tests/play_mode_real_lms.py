# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Play the shuffled LMS list through its final row and restore the room."""
import time


def check_changes(c):
    # Exercise changes on an advancing clock, including a real playlist permutation.
    s, cli, mac, wait, items = (c[k] for k in ('sonos', 'cli', 'mac', 'wait', 'items'))
    uri = s.position['TrackURI']
    stamp = s.position.stamp
    mark = len(s.requests)
    for repeat in (1, 2, 0):
        cli(f'playlist repeat {repeat}', mac)
        time.sleep(1)
        assert cli('playlist repeat ?', mac)[-1] == str(repeat)
    # A repeat change writes only the setting and preserves the playing clock.
    from repeat_real_lms import writes
    assert writes(s, mark) == ['SetPlayMode'] * 3, writes(s, mark)
    assert [r[1]['NewPlayMode'] for r in s.requests[mark:] if r[0] == 'SetPlayMode'] == [
        'REPEAT_ONE', 'REPEAT_ALL', 'NORMAL']
    mark = len(s.requests)
    cli('playlist shuffle 1', mac)
    order = [w[6:] for w in cli('status 0 3 tags:d', mac) if w.startswith('title:')]
    wait(lambda: [i['metadata']['title'] for i in items()] == order, 5, 'LMS order')
    time.sleep(1)
    assert s.position['TrackURI'] == uri and s.position.stamp == stamp
    assert not any(r[0] in ('Play', 'Seek', 'Pause', 'Stop', 'SetPlayMode', 'SetAVTransportURI')
                   for r in s.requests[mark:])
    assert len(c['packets']('STMs')) == 1, len(c['packets']('STMs'))
    print('PASS 5 live repeat and shuffle, same running clock and URI', order, flush=True)


def play_list(c):
    # Reach each boundary using the speaker's own policy, with real row audio.
    s, cli, mac, wait, packets = (c[k] for k in ('sonos', 'cli', 'mac', 'wait', 'packets'))
    assert s.play_mode == 'NORMAL', ('expected NORMAL', s.play_mode)
    for index in range(3):
        assert s.position['Track'] == str(index + 1)
        s.read_audio()
        # Check the decoded 24-bit prefix against the LMS row's 16-bit fixture.
        row = c['items']()[index]['metadata']['title']
        source = (c['base'] / ('input-' + row.split()[-1] + '.wav')).read_bytes()[44:44+4096]
        expected = b''.join(b'\0' + source[i:i+2] for i in range(0, len(source), 2))
        assert s.audible_bodies[-1][44:] == expected[:4096], ('PCM', row)
        wait(lambda: len(packets('STMs')) == index + 1)
        wait(lambda: cli('playlist index ?', mac)[-1] == str(index))
        assert cli('title ?', mac)[-1] == row
        with s.lock:
            s.position['RelTime'] = '00:00:22'
        time.sleep(2)
        s.finish_row()
    wait(lambda: cli('mode ?', mac)[-1] == 'stop')
    assert s.transport_state == 'STOPPED' and len(packets('STMu')) == 1
    assert len(packets('STMs')) == 3
    print('PASS 1,2 LMS order, three starts, one natural stop', flush=True)


def run(c, case):
    if case == 'limit':
        return limited_playlist(c)
    # A mode inherited from a previous controller must survive release exactly.
    s, cli, mac, wait = (c[k] for k in ('sonos', 'cli', 'mac', 'wait'))
    # Run the repeat cases in the same isolated real server fixture.
    if case in ('1', '2'):
        import repeat_real_lms
        return repeat_real_lms.run(c, case)
    s.realtime = True
    s.play_mode = 'SHUFFLE_REPEAT_ONE'
    cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:3]), mac)
    wait(lambda: len(c['items']()) == 3 and s.transport_state == 'PLAYING')
    wait(lambda: c['packets']('STMs'))
    if case == 'order':
        check_changes(c)
        play_list(c)
    else:
        cli('stop', mac)
        wait(lambda: not c['items']() and s.crossfade)
        time.sleep(.5)
        modes = [r[1]['NewPlayMode'] for r in s.actions('SetPlayMode')]
        assert modes == ['NORMAL', 'SHUFFLE_REPEAT_ONE'], ('take and restore', modes)
        assert s.play_mode == modes[-1]
        print('PASS 6 exact mode restored', modes, flush=True)


def limited_playlist(c):
    """Use a two-row mirror so all boundaries run against a real LMS."""
    s, cli, mac, wait, packets = (c[k] for k in ('sonos', 'cli', 'mac', 'wait', 'packets'))
    s.realtime = True
    load = 'playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:4])
    log = c['base'] / 'bridge.log'

    def command(line):
        return cli(line, mac)[-1]

    def playing(index):
        wait(lambda: s.transport_state == 'PLAYING' and len(c['items']()) == 2
             and int(s.position['Track']) == index + 1 and command('playlist index ?') == str(index))

    errors = []
    for case, index in [('end', 0), ('jump', 0), ('start', 2), ('repeat', 0)]:
        command('stop')
        command('playlist clear')
        time.sleep(2)
        command('playlist repeat ' + ('2' if case == 'repeat' else '0'))
        mark = len(log.read_text())
        ends = len(packets('STMu'))
        command(load + ' play_index:' + str(index))
        if case != 'start':
            playing(index)
            time.sleep(2)
        if case == 'repeat':
            assert s.play_mode == 'NORMAL' and 'repeat unsupported reason=window' in log.read_text()[mark:]
            continue
        if case == 'jump':
            command('playlist index 2')
        if case == 'end':
            command('time 16')
            time.sleep(4)
            s.prefetch_row(2)
            time.sleep(4)
            s.finish_row()
            playing(1)
            time.sleep(2)
            command('time 16')
            time.sleep(8)
            s.finish_row()
        time.sleep(4)
        trace = log.read_text()[mark:]
        stopped = s.transport_state == 'STOPPED' and command('mode ?') == 'stop'
        stops = trace.count(' command=stop')
        natural = trace.count('end decision=natural')
        signals = len(packets('STMu')) - ends
        print(case, s.transport_state, command('mode ?'), command('playlist index ?'), command('time ?'),
              'stops', stops, 'natural', natural, 'STMu', signals, flush=True)
        if case == 'end':
            if not stopped or natural != 1 or signals + stops != 1:
                errors.append('last mirrored row did not stop once')
            if not stopped:
                continue
            command('playlist index 0')
            playing(0)
        elif not stopped or stops != 1 or trace.count('reason=playlist-limit') != 1 or 'end decision=fault' in trace:
            errors.append(case + ' beyond limit did not stop cleanly')
    assert not errors, errors
    print('PASS playlist limit, restart, jump, start and repeat exclusion', flush=True)
