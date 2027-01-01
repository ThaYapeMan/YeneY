# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Follow paused speaker moves against the released LMS plugin."""
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

from captured_app_test import Playback
from exact_position.fixture import with_fixture, install_plugin

PLUGIN = Path(__file__).resolve().parents[2] / 'lms-yeney-link'
PIN = 'd5af84fd91a017a265fa4647498e51c8fa0af9bf'


def install(base):
    # Pin both plugins so a local edit cannot change the gate.
    install_plugin(base)
    commit = subprocess.check_output(['git', '-C', PLUGIN, 'rev-parse', 'HEAD'], text=True).strip()
    assert commit == PIN and not subprocess.check_output(['git', '-C', PLUGIN, 'status', '--porcelain'])
    print('YeneY Link fixture', commit)
    dest = base / 'cache/InstalledPlugins/Plugins/YeneYLink'
    shutil.copytree(PLUGIN / 'Plugins/YeneYLink', dest)
    if sys.argv[1] == 'unsupported':
        # Simulate a controller API failure after successful discovery.
        with (dest / 'PausedPosition.pm').open('a') as out:
            out.write("\nsub apply { die 'incompatible controller' }\n1;\n")


def clocks(room):
    status = room.c['cli']('status - 1', room.c['mac'])
    return float(room.cli('time ?')), float(next(t[5:] for t in status if t.startswith('time:')))


def moves(room):
    return [line.split('pausedposition ')[1] for line in room.log.read_text().splitlines()
            if 'yeneylink pausedposition ' in line]


def drag(room, target, result):
    # Time both public queries from the app command, including speaker delivery.
    before = clocks(room)
    count = len(moves(room))
    start = time.monotonic()
    room.app.drag(target)
    expected = (target, target) if result == 'applied' else before
    while True:
        observed = clocks(room)
        elapsed = time.monotonic() - start
        if observed == expected or elapsed >= .5:
            break
        time.sleep(.005)
    print('paused clocks', before, observed, 'after', elapsed, flush=True)
    assert observed == expected and elapsed <= .5
    room.wait(lambda: room.received(target * 1000), 'STAT while paused')
    # Recheck after delivery so a rejection cannot hide a late clock change.
    assert clocks(room) == expected
    assert room.s.transport_state == 'PAUSED_PLAYBACK'
    assert moves(room)[count:] == [f'{target:.3f} result={result}']


def resume(room, target, mark):
    room.app.press('play')
    room.wait(lambda: room.cli('mode ?') == 'play', 'resume')
    room.wait(lambda: target <= float(room.cli('time ?')) < target + 2, 'resume position')
    time.sleep(.5)
    assert target < float(room.cli('time ?')) < target + 3
    # App actions go through the controller, so these are bridge writes only.
    writes = [r[0] for r in room.s.requests[mark:] if not r[0].startswith('Get') and r[0] != 'Browse']
    print('speaker writes', writes)
    assert not writes, writes


def exercise(c):
    room = Playback(c)
    room.ready()
    room.wait(lambda: float(room.cli('time ?')) > 3, 'settled')
    # UPnP can announce pause before the position feed delivers its first held sample.
    delayed = sys.argv[1] == 'delayed'
    if delayed:
        room.s.local_api.state_override = 'PLAYBACK_STATE_PLAYING'
    room.app.press('pause')
    room.wait(lambda: room.cli('mode ?') == 'pause', 'pause')
    if delayed:
        room.s.local_api.state_override = None
    mark = len(room.s.requests)
    case = sys.argv[1]
    result = 'unsupported' if case == 'unsupported' else 'applied'
    target = 1 if case == 'back' else 12
    drag(room, target, result)
    if case == 'twice':
        target = 18
        drag(room, target, result)
    if case == 'lms':
        room.cli('time 17')
        room.wait(lambda: clocks(room) == (17, 17), 'LMS owns the new time')
        time.sleep(.6)
        assert clocks(room) == (17, 17)
    else:
        resume(room, target, mark)
    if case == 'resume':
        # Finish the row at the speaker and check that LMS selects the successor once.
        room.s.finish_row()
        room.s.notify_transport()
        room.wait(lambda: room.cli('playlist index ?') == '1', 'next track')
        time.sleep(.6)
        assert room.indices() == ['1'], room.indices()
    assert len(moves(room)) == (2 if case == 'twice' else 1)
    print('PASS YeneY Link', case, moves(room))


if __name__ == '__main__':
    os.environ.update(YENEY_FAKE_WEBSOCKET='1', YENEY_POSITION_SOURCE='websocket')
    with_fixture(exercise, setup=install, bridge_environment={'YENEY_QUEUE_PACING': 'off'})
