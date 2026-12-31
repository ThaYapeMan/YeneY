# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""A real LMS and independent renderer through seeded observation loss."""
from contextlib import closing
import time
import re

from queue_sonos_fake import ReadLoss, request
from served_queue_audio import RowReader
from timing_room_real_lms import app_position


def admit(c):
    # A short first row ends naturally. Its successor covers the remaining five minutes.
    s, cli, mac = c['sonos'], c['cli'], c['mac']
    s.realtime = True
    ids = c['window_ids']
    cli('playlistcontrol cmd:load track_id:' + ids[2] + ',' + ids[0], mac)
    c['wait'](lambda: len(c['items']()) == 2 and s.transport_state == 'PLAYING')
    conn, response = request(c['items']()[0]['uri'])
    with closing(conn), closing(response):
        data = RowReader(response).read_wav()
    assert len(data) == int.from_bytes(data[4:8], 'little')+8
    return s


def blackout(c, journal, start):
    # Restore observations only after the silence decision has become visible.
    s = c['sonos']
    c['wait'](lambda: 'reason=speaker-unreachable' in journal(), 22, 'one silence decision')
    print('silence decision', time.monotonic()-start, flush=True)
    time.sleep(max(0, start+25-time.monotonic()))
    assert journal().count('queue end decision=fault ') == 1
    assert c['cli']('mode ?', c['mac'])[-1] == 'stop' and not s.actions('Stop')
    s.loss = None
    s.notify_transport()
    c['wait'](lambda: s.transport_state == 'STOPPED' and not c['items'](), 15, 'returned speaker')


def check_track(c, journal):
    # Compare the audible row to the public player index at every checkpoint.
    s = c['sonos']
    index = int(c['cli']('playlist index ?', c['mac'])[-1])
    assert 'decision=fault' not in journal()
    assert index+1 == int(s.position['Track']), (index, s.position['Track'])
    assert c['items']()[index]['uri'] == s.position['TrackURI']


def exercise(c, journal, start, moves):
    s, cli, mac, wait = c['sonos'], c['cli'], c['mac'], c['wait']

    def until(second):
        while time.monotonic() < start+second:
            check_track(c, journal)
            time.sleep(min(2, max(0, start+second-time.monotonic())))

    # Move the speaker at the natural boundary without a playlist command.
    wait(lambda: s.position.milliseconds() >= 24000, 25, 'natural row end')
    moves.append(time.monotonic())
    c['select_item'](1)
    wait(lambda: cli('playlist index ?', mac)[-1] == '1', 20, 'natural successor observed')
    until(85)
    cli('time 12', mac)
    wait(lambda: any(r[1]['Unit'] == 'REL_TIME' for r in s.actions('Seek')), 30, 'LMS rewind')
    moves.append(s.actions('Seek')[-1][3])
    until(155)
    moves.append(time.monotonic())
    app_position(s, 4)
    wait(lambda: float(cli('time ?', mac)[-1]) < 30, 25, 'app rewind')
    # A rewind observed below the producer offset must also reanchor LMS (I5).
    until(210)
    rewinds = journal().count('reason=speaker-rewind command=time ')
    assert rewinds == journal().count('decision=time-command lms_commands=1') <= 1
    assert len([r for r in s.actions('Seek') if r[1]['Unit'] == 'REL_TIME']) == 1
    cli('pause 1', mac)
    wait(lambda: s.transport_state == 'PAUSED_PLAYBACK', 30, 'pause')
    check_track(c, journal)
    time.sleep(5)
    cli('pause 0', mac)
    wait(lambda: s.transport_state == 'PLAYING', 30, 'resume')
    until(300)
    check_track(c, journal)
    # Keep loss through the final Stop. Further independent faults during
    # row removal belong to the separate cleanup tests, under the same deadline.
    end = time.monotonic()
    cli('stop', mac)
    wait(lambda: s.transport_state == 'STOPPED', 30, 'confirmed Stop')
    s.loss = None
    print('confirmed Stop seconds', time.monotonic()-end, flush=True)
    wait(lambda: s.transport_state == 'STOPPED' and not c['items'](),
         end+30-time.monotonic(), 'confirmed release')
    assert journal().count('queue end decision=fault ') == 0


def running_reports(records, start, moves):
    # STMt is relative to the LMS producer. STMf discards its origin, including
    # the idle zero before STMs on resume. Check every pair within a live stream.
    # A real rewind can be observed several polls after it physically happened.
    # Allow exactly its one crossing into the target range, within the seek check.
    drag = moves[2] if len(moves) == 3 else None
    playing, previous = True, None
    reports, resets, decreases = 0, [], []
    for r in records:
        if r['when'] < start:
            continue
        event = r.get('event')
        if event == 'STMf':
            if drag and r['when'] >= drag:
                drag = None
            previous, playing = None, False
        if event == 'STMs':
            playing = True
            resets.append(round(r['when']-start, 3))
        if event != 'STMt' or not playing:
            continue
        now = r['when']
        value = int.from_bytes(bytes.fromhex(r['body'])[43:47], 'big')
        if previous:
            when, old = previous
            if drag and drag <= now <= drag+25 and old > 30000 and value < 30000:
                print('app rewind observed', round(now-drag, 3), old, value)
                drag = None
            elif old > value and not any(when <= t <= now for t in moves[:2]):
                decreases.append((old-value, round(now-start, 3), old, value))
        previous = now, value
        reports += 1
    print('producer starts', resets)
    return reports, decreases


def statistics(c, journal, start, loss, moves):
    # Count the actual recovery loops from the bridge and losses from the renderer.
    print('release requests', [(round(r[3]-start, 3), r[0]) for r in c['sonos'].requests
                               if r[3] >= start+300])
    print('release losses', [(round(t-start, 3), a) for t, k, a, failed in loss.reads
                             if failed and t >= start+300])
    print('release state', c['sonos'].transport_state, len(c['items']()))
    print('pause actions', [(round(r[3]-start, 3), r[0]) for r in c['sonos'].requests
                            if 208 <= r[3]-start <= 224])
    print('pause reports', [(round(r['when']-start, 3), r['event'],
                             int.from_bytes(bytes.fromhex(r['body'])[43:47], 'big'))
                            for r in c['tap'].records if 208 <= r['when']-start <= 224
                            and r.get('event') in ('STMt', 'STMp', 'STMs', 'STMf')])
    reports, decreases = running_reports(c['tap'].records, start, moves)
    repeats = re.findall(r'speaker answering silent_ms=\d+ unanswered=(\d+)', journal())
    print('repeats', sum(map(int, repeats)), 'WS losses', sum(r[3] for r in loss.reads if r[1]=='ws'))
    print('reads', len(loss.reads), 'lost', sum(r[3] for r in loss.reads),
          'recovery episodes', journal().count('speaker answering'),
          'ws ends', journal().count('websocket connection=end'), 'reports', reports,
          'moves', [round(t-start, 3) for t in moves], 'drops', sorted(decreases, reverse=True)[:12],
          'Stops', len(c['sonos'].actions('Stop')), flush=True)
    print('speaker seeks', [l for l in journal().splitlines() if 'speaker-seek ' in l])
    if loss.percent < 100:
        assert reports > 0
    return max(decreases, default=(0,))[0]


def soak(c, case):
    # Seed the observations only after reading the first row in full.
    _, seed, percent = case.split('-')
    s = admit(c)
    log = c['base'] / 'bridge.log'
    mark = len(log.read_text())
    journal = lambda: log.read_text()[mark:]
    moves = []
    start = time.monotonic()
    s.loss = loss = ReadLoss(int(seed), int(percent))
    try:
        if loss.percent == 100:
            blackout(c, journal, start)
        else:
            exercise(c, journal, start, moves)
    finally:
        s.loss = None
        drop = statistics(c, journal, start, loss, moves)
    assert len(s.actions('Stop')) == 1
    if loss.percent < 100:
        assert drop <= 30, drop
