# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Observable transport equivalents on the guarded speaker interface."""


import time

# Supposed boundary, only 1.8 s and 9 s bracket it in the captures.
PREVIOUS_SECONDS = 3


class App:
    def __init__(self, send, local=None):
        self.send = send
        self.local = local
        self.play_mode = 'NORMAL'
        if local:
            self.browse()

    def press(self, button, *, elapsed=None, restart=None):
        # A forced choice lets callers probe either side of the unknown boundary.
        if button == 'previous':
            if restart is None:
                if elapsed is None:
                    h, m, s = self.send('GetPositionInfo')['RelTime'].split(':')
                    elapsed = 3600*int(h) + 60*int(m) + float(s)
                restart = elapsed >= PREVIOUS_SECONDS
            if restart:
                return self.send('SeekTime 00:00:00')
        return self.send({'next': 'Next', 'previous': 'Previous', 'pause': 'Pause',
                          'play': 'Play', 'stop': 'Stop'}[button])

    def tap(self, row):
        if row < 1:
            raise ValueError('Rows start at one')
        # The second request also starts a row selected while paused.
        self.send(f'SeekTrack {row:d}')
        time.sleep(.05)
        return self.press('play')

    def drag(self, seconds):
        minutes, seconds = divmod(seconds, 60)
        hours, minutes = divmod(minutes, 60)
        return self.send(f'SeekTime {hours:d}:{minutes:02d}:{seconds:02d}')

    def mode(self, mode):
        response = self.send('SetPlayMode ' + mode)
        self.play_mode = mode
        return response

    # Keep actions outside the gateway vocabulary on the local interface.
    def extra(self, action, **args):
        if not self.local:
            raise ValueError(f'{action} is unavailable through the real-room gateway')
        return self.local(action, args)

    def repeat(self):
        cycle = {'NORMAL': 'REPEAT_ALL', 'REPEAT_ALL': 'REPEAT_ONE', 'REPEAT_ONE': 'NORMAL'}
        self.mode(cycle[self.play_mode])

    def shuffle(self, enabled):
        self.mode('SHUFFLE_NOREPEAT' if enabled else 'NORMAL')
        self.browse()

    def crossfade(self, enabled):
        self.extra('SetCrossfadeMode', CrossfadeMode=str(int(enabled)))

    def mute(self, enabled):
        self.extra('SetMute', Channel='Master', DesiredMute=str(int(enabled)))

    def volume(self, values):
        # Stay inside the measured 20–90 ms interval.
        for index, value in enumerate(values):
            if index:
                time.sleep(.05)
            self.extra('SetVolume', Channel='Master', DesiredVolume=str(value))

    def browse(self):
        if not self.local:
            return self.send('Queue 0 100')
        reply = self.extra('Browse', ObjectID='Q:0', BrowseFlag='BrowseDirectChildren',
                           Filter='dc:title,res,dc:creator,upnp:artist,upnp:album,upnp:albumArtURI',
                           StartingIndex='0', RequestedCount='100', SortCriteria='')
        self.revision = str(reply['UpdateID'])
        return reply

    # Only reorder uses the revision returned by the last queue read.
    def move(self, row, before):
        self.extra('ReorderTracksInQueue', StartingIndex=str(row), NumberOfTracks='1',
                   InsertBefore=str(before), UpdateID=self.revision)
        return self.browse()

    def remove(self, row):
        self.extra('RemoveTrackRangeFromQueue', StartingIndex=str(row), NumberOfTracks='1', UpdateID='0')
        return self.browse()

    def clear(self):
        self.extra('RemoveAllTracksFromQueue')
        return self.browse()
