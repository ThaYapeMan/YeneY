# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Navigation after an LMS move while file conversion is unfinished."""
import time

from seek_decisions import assert_moves
from hires_lms_move_test import lms_time, run
from queue_binary_test import Device
from sonos_app import App


def app_for(speaker):
    # Drive the same transport actions as the Sonos controller.
    def send(command):
        action, _, target = command.partition(' ')
        args = dict(InstanceID='0')
        if action == 'SeekTime':
            action = 'Seek'
            args.update(Unit='REL_TIME', Target=target)
        device = object.__new__(Device)
        device.server = speaker
        assert device.action('AVTransport', action, args) == ({}, None)
    return App(send)


def drags(bridge, uri, app):
    # The echo of the LMS time command below the offset must not seek again.
    bridge.native_flac.rewind = lambda target: lms_time(bridge, target)
    seeks = len(bridge.sonos.actions('Seek'))
    for target in (19, 3):
        app.drag(target)
        bridge.until(lambda: bridge.sonos.transport_state == 'PLAYING')
        time.sleep(1)
        assert bridge.items()[0]['uri'] == uri
    bridge.until(lambda: len(bridge.packets('STMs')) == 3, 5)
    assert len(bridge.sonos.actions('Seek')) == seeks
    assert len([cmd for cmd in bridge.commands if cmd.startswith('time ')]) == 1


def exercise(bridge, model, case):
    # Compare natural successor fetch times from the same point in playback.
    server = bridge.native_flac
    speaker = bridge.sonos
    bridge.until(lambda: model.frame > 0 and bridge.packets('STMs'))
    uri = bridge.items()[0]['uri']
    start = time.monotonic()
    if case == 'unmoved':
        server.release.set()
    else:
        seeks = len(speaker.actions('Seek'))
        lms_time(bridge, 20 if case == 'end' else 12)
        if case in ('joined', 'wav'):
            bridge.until(lambda: bridge.items() and bridge.items()[0]['uri'] != uri, 6)
            # Joined and WAV fallbacks still own exactly one decision.
            assert_moves(bridge.base, [(12, 'replaced')])
            return
        if case == 'shutdown':
            assert server.seeking.wait(2)
            return
        bridge.until(lambda: len(speaker.actions('Seek')) == seeks+1, 5)
        bridge.until(lambda: len(bridge.packets('STMs')) == 2, 5)
        assert bridge.items()[0]['uri'] == uri
    app = app_for(speaker)
    if case == 'drags':
        drags(bridge, uri, app)
    elif case == 'next':
        app.press('pause')
        assert speaker.transport_state == 'PAUSED_PLAYBACK'
        app.press('play')
        assert speaker.transport_state == 'PLAYING'
        app.press('next')
        bridge.until(lambda: speaker.position['Track'] == '2' and model.current is bridge.items()[1])
        bridge.until(lambda: len(bridge.packets('STMs')) == 3, 5)
    else:
        bridge.until(lambda: hasattr(server, 'successor'), 4)
        print(case, 'fetch_ms', round((server.successor-start)*1000), flush=True)
        if case == 'end':
            bridge.until(lambda: speaker.position['Track'] == '2', 6)
            bridge.until(lambda: len(bridge.packets('STMs')) == 3, 3)
            assert len(bridge.packets('STMs')) == 3
            assert not speaker.actions('Next')
    # A drag below the offset causes one LMS echo, with no second speaker seek.
    moves = [] if case == 'unmoved' else [(20 if case == 'end' else 12, 'kept')]
    if case == 'drags':
        moves.append((3, 'kept'))
    assert_moves(bridge.base, moves)
    assert not speaker.errors, speaker.errors


if __name__ == '__main__':
    for case in ('unmoved', 'end', 'joined', 'wav', 'next', 'drags'):
        run(case=case)
        print('PASS', case, flush=True)
    for rate in (44100, 48000):
        # Regular rates keep the same clock, including before storage catches up.
        run(rate, 3, 12, True)
        run(rate, 1, 12)
