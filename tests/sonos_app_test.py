# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Decode gateway actions independently into the imitation AVTransport."""
from queue_sonos_fake import Coordinator, Handler, Controller
from sonos_app import App


def test_buttons():
    speaker = Coordinator()
    sent = []

    def send(line):
        sent.append(line)
        action, _, value = line.partition(' ')
        args = dict(InstanceID='0')
        if action in ('SeekTrack', 'SeekTime'):
            args.update(Unit='TRACK_NR' if action == 'SeekTrack' else 'REL_TIME', Target=value)
            action = 'Seek'
        elif action == 'SetPlayMode':
            args.update(NewPlayMode=value)
        handler = object.__new__(Handler)
        handler.server = speaker
        assert Handler.action(handler, 'AVTransport', action, args) == ({}, None)

    try:
        speaker.items = [dict(uri=str(i)) for i in range(8)]
        speaker.uri = 'x-rincon-queue:RINCON_TEST#0'
        speaker.crossfade = False
        speaker.follow_controls = True
        speaker.position['Track'] = '1'
        app = App(send)
        app.press('next')
        assert speaker.position['Track'] == '2'
        app.press('previous', elapsed=1.8)
        assert speaker.position['Track'] == '1'
        app.press('pause')
        assert speaker.transport_state == 'PAUSED_PLAYBACK'
        app.press('play')
        assert speaker.transport_state == 'PLAYING'
        app.tap(7)
        app.drag(125)
        assert speaker.position['Track'] == '7' and speaker.position['RelTime'] == '00:02:05'
        for mode in ('REPEAT_ALL', 'SHUFFLE_NOREPEAT'):
            app.mode(mode)
            assert speaker.play_mode == mode
        app.press('stop')
        assert speaker.transport_state == 'STOPPED'
        assert sent == ['Next', 'Previous', 'Pause', 'Play', 'SeekTrack 7', 'Play', 'SeekTime 0:02:05',
                        'SetPlayMode REPEAT_ALL', 'SetPlayMode SHUFFLE_NOREPEAT', 'Stop']
    finally:
        speaker.close()


def test_capture():
    # Check exact wire arguments independently of bridge reaction.
    s = Coordinator()
    try:
        s.items = [dict(uri=str(i)) for i in range(4)]
        s.uri = 'x-rincon-queue:RINCON_TEST#0'
        s.crossfade = False
        controller = Controller(s)
        app = App(controller.send, controller.call)
        app.tap(2)
        seek, play = controller.calls[-2:]
        assert seek[1] == 'Seek' and seek[2]['Unit'] == 'TRACK_NR'
        assert play[0]-seek[0] >= .05 and play[2]['Speed'] == '1'
        app.press('previous', elapsed=9)
        assert controller.calls[-1][2]['Target'] == '00:00:00'
        app.press('previous', restart=False)
        assert s.position['Track'] == '1'
        for mode in ('REPEAT_ALL', 'REPEAT_ONE', 'NORMAL'):
            app.repeat()
            assert s.play_mode == mode
        for enabled in (True, False):
            app.shuffle(enabled)
            assert s.play_mode == ('SHUFFLE_NOREPEAT' if enabled else 'NORMAL')
            app.mute(enabled)
            app.crossfade(enabled)
            assert s.muted == s.crossfade == enabled
        app.volume([10, 12, 14])
        assert [x[2]['DesiredVolume'] for x in controller.calls[-3:]] == ['10', '12', '14']
        revision = s.update
        assert app.move(4, 2)['UpdateID'] == revision+1
        assert app.remove(3)['TotalMatches'] == 3
        assert app.clear()['TotalMatches'] == 0 and s.update == revision+3
    finally:
        s.close()


def test_library_hours():
    from datetime import datetime
    from real_room import library_closed
    # Wednesday and Saturday in the room's local time.
    for day, end in ((23, 9), (26, 10)):
        for hour in range(24):
            clock = datetime(2026, 12, day, hour)
            assert library_closed({}, clock) == (1 <= hour < end)
            assert not library_closed({'library_closed': None}, clock)
            custom = dict(start=2, weekday_end=5, weekend_end=5)
            assert library_closed({'library_closed': custom}, clock) == (2 <= hour < 5)


if __name__ == '__main__':
    test_capture()
    test_library_hours()
    test_buttons()
