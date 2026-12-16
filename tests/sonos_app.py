# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Observable transport equivalents on the guarded speaker interface."""


class App:
    def __init__(self, send):
        self.send = send

    def press(self, button):
        return self.send({'next': 'Next', 'previous': 'Previous', 'pause': 'Pause',
                          'play': 'Play', 'stop': 'Stop'}[button])

    def tap(self, row):
        if row < 1:
            raise ValueError('Rows start at one')
        return self.send(f'SeekTrack {row:d}')

    def drag(self, seconds):
        minutes, seconds = divmod(seconds, 60)
        hours, minutes = divmod(minutes, 60)
        return self.send(f'SeekTime {hours:d}:{minutes:02d}:{seconds:02d}')

    def mode(self, mode):
        return self.send('SetPlayMode ' + mode)
