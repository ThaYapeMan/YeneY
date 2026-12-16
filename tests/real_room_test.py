# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Exercise the room guard and teardown without any network connections."""
import signal
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch, Mock

import real_room


class RoomTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            self.addCleanup(signal.signal, sig, signal.getsignal(sig))
        with patch.object(real_room, 'CACHE', Path(tmp.name)):
            self.room = real_room.Room({'gateway': ['invalid', 0], 'rooms': {
                'test': {'minutes': 5, 'player': 'player'}}}, 'test')
        self.room.state = Mock(return_value={
            'volume': '10', 'mode': 'stop', 'playmode': 'NORMAL', 'playlist shuffle': '1',
            'playlist repeat': '2', 'mixer muting': '0', 'playlist tracks': '0'})
        self.room.discover = Mock()
        self.room.mode = Mock(return_value='NORMAL')
        self.room.speaker = Mock(return_value={'CurrentMute': '1', 'CurrentVolume': '0'})
        self.room.wait = Mock()

    def test_busy(self):
        self.room.state.return_value['mode'] = 'play'
        with self.assertRaises(SystemExit) as exc:
            self.room.run()
        self.assertEqual(exc.exception.code, 75)
        self.assertFalse(self.room.taken)
        self.room.discover.assert_not_called()

    @patch('time.sleep')
    def test_interrupt(self, sleep):
        calls = []

        def lms(cmd, first=False):
            calls.append(cmd)
            if first:
                self.room.taken = True
            return ['1']

        self.room.lms = lms
        self.room.cases = lambda: [('01 interrupt', real_room.interrupt)]
        with self.assertRaises(KeyboardInterrupt):
            self.room.run()
        self.assertEqual(calls[-5:], ['stop', 'playlist clear', 'playlist shuffle 1',
                                      'playlist repeat 2', 'mixer muting 0'])
        self.assertTrue(tarfile.is_tarfile(self.room.folder.with_suffix('.tar.gz')))


if __name__ == '__main__':
    unittest.main()
