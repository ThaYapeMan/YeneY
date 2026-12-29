# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Drive the speaker independently of LMS and watch the bridge's decisions."""
import os
import re
import sys
import time

from exact_position.fixture import with_fixture
from queue_sonos_fake import Controller
from sonos_app import App


class Playback:
    def __init__(self, c, connect=True):
        self.c = c
        self.s = c['sonos']
        self.s.realtime = True
        self.device = Controller(self.s)
        self.log = c['base']/'bridge.log'
        self.cli('playlistcontrol cmd:load track_id:' + ','.join(c['window_ids'][:4]))
        self.wait(lambda: self.s.transport_state == 'PLAYING', 'playing')
        if connect:
            self.app = App(self.device.send, self.device.call)

    def cli(self, command):
        return self.c['cli'](command, self.c['mac'])[-1]

    def wait(self, predicate, label):
        self.c['wait'](predicate, 15, label)

    def ready(self):
        # Wait for the complete queue except in the early navigation reproducer.
        self.wait(lambda: len(self.s.items) == 4, 'four rows')
        self.app.browse()

    def indices(self):
        return re.findall(r'LMS mutation reason=\S+ command=playlist index (\d+)', self.log.read_text())

    def navigate(self, action, index):
        # Include the echo period so duplicate writes cannot pass unnoticed.
        before = self.indices()
        action()
        self.wait(lambda: self.cli('playlist index ?') == str(index), 'LMS follows row')
        time.sleep(1)
        assert self.indices() == before + [str(index)], self.indices()
        assert self.s.transport_state == 'PLAYING'

    def early(self):
        self.navigate(lambda: self.app.press('next'), 1)
        self.navigate(lambda: self.app.press('previous'), 0)

    def late(self):
        self.app.drag(10)
        self.wait(lambda: float(self.cli('time ?')) >= 9, 'late position')
        self.app.press('previous')
        self.wait(lambda: float(self.cli('time ?')) < 2, 'restart')
        assert not self.indices() and self.cli('playlist index ?') == '0'

    def row(self):
        self.navigate(lambda: self.app.tap(3), 2)
        assert self.s.position['Track'] == '3'

    def paused(self):
        # Avoid the separate early pause case before the first clock report.
        self.wait(lambda: float(self.cli('time ?')) > 3, 'settled clock')
        self.app.press('pause')
        self.wait(lambda: self.cli('mode ?') == 'pause', 'pause')
        self.app.drag(12)
        # LMS freezes its CLI clock while paused. Inspect the packets it receives.
        self.wait(lambda: self.received(12000), 'paused position')
        print('paused LMS CLI', self.cli('time ?'))
        assert self.s.transport_state == 'PAUSED_PLAYBACK'
        self.app.press('play')
        self.wait(lambda: self.cli('mode ?') == 'play', 'resume')
        self.wait(lambda: 12 <= float(self.cli('time ?')) < 14, 'resumed position')

    def received(self, target):
        reports = self.c['packets']('STMt')
        return reports and int.from_bytes(bytes.fromhex(reports[-1]['body'])[43:47], 'big') == target

    def edits(self):
        # Original row four moves ahead of two. Removing two leaves four as Next.
        uri = self.s.items[3]['uri']
        self.app.move(4, 2)
        self.app.remove(3)
        self.navigate(lambda: self.app.press('next'), 3)
        assert self.s.position['TrackURI'] == uri

    def mute(self):
        self.wait(lambda: bool(getattr(self.s, 'volume_callback', '')), 'mixer subscription')
        for enabled in (True, False):
            self.app.mute(enabled)
            self.wait(lambda: self.cli('mixer muting ?') == str(int(enabled)), 'LMS mute')

    def clear(self):
        assert not self.s.crossfade
        self.app.clear()
        self.wait(lambda: self.cli('mode ?') == 'stop' and self.s.crossfade, 'release')
        time.sleep(1)
        assert len(re.findall(r'LMS mutation reason=\S+ command=stop\b', self.log.read_text())) == 1


def exercise(c):
    room = Playback(c)
    room.ready()
    getattr(room, sys.argv[1])()
    print('PASS captured app', sys.argv[1])


def run(driver):
    # Use public LMS queries and the speaker's precise position events.
    os.environ.update(YENEY_FAKE_WEBSOCKET='1', YENEY_POSITION_SOURCE='websocket')
    with_fixture(driver, bridge_environment={'YENEY_LMS_VOLUME':'speaker', 'YENEY_QUEUE_PACING':'off'})


if __name__ == '__main__':
    run(exercise)
