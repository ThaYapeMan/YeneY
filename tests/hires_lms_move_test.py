# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""An early LMS time command should keep the entire playing row."""
import os
import threading
import time
from http.server import ThreadingHTTPServer

from seek_decisions import assert_moves
from hires_move_test import Download, frame_offsets
from queue_binary_test import Binary, HTTP
from queue_sonos_fake import FiniteDeviceAudio


def lms_time(bridge, seconds):
    # LMS restarts the stream at the FLAC frame containing the requested time.
    bridge.source_ms = int(seconds * 1000)
    bridge.lms.strm('q')
    frame = int(seconds * bridge.rates[0]) // 4096
    source = HTTP(bridge.bodies[0][bridge.native_flac.frames[frame]:])
    bridge.sources.append(source)
    bridge.lms.strm('s', source, fmt='f')
    bridge.lms.strm('u')


def check_move(bridge, model, delay, target, control):
    # Wait for the imitation speaker to play the requested interval of the held row.
    speaker = bridge.sonos
    bridge.until(lambda: model.frame >= delay * model.row.header.rate if model.frame else False, 10)
    uri = bridge.items()[0]['uri']
    edits = len(speaker.edit_events)
    seeks = len(speaker.actions('Seek'))
    lms_time(bridge, target)
    time.sleep(2)
    elapsed = bridge.elapsed()
    # Check after STAT so the assertion cannot shift the sample.
    assert_moves(bridge.base, [(target, 'kept')])
    rate = model.row.header.rate
    with model.audio_lock:
        moves = [args['Target'] for _, args, *_ in speaker.actions('Seek')[seeks:]
                 if args['Unit'] == 'REL_TIME']
        result = (speaker.position['TrackURI'] == uri and bridge.items()[0]['uri'] == uri,
                  sum(name in ('AddURIToQueue', 'RemoveTrackRangeFromQueue', 'AddMultipleURIsToQueue')
                      for name, _ in speaker.edit_events[edits:]), moves, model.clock_frame / rate,
                  model.row.header.samples / model.row.header.rate)
        print('move', bridge.rates[0], delay, target, control, result, 'elapsed', elapsed, flush=True)
        assert result[:2] == (True, 0) and len(moves) == 1, result
        assert list(map(int, moves[0].split(':'))) == [0, 0, int(target)]
        assert int(target) <= result[3] <= target + 3 and result[4] == 24
        # LMS adds the offset. All stored controls agree to the speaker's
        # whole second, including when STAT uses a fitted subsecond clock.
        assert (bridge.source_ms + elapsed) // 1000 == int(result[3]) == int(target) + 1
        if not control and target >= 12:
            assert bridge.native_flac.seeking.is_set()


def run(rate=96000, delay=3, target=18, control=False, case=None):
    # Keep the original response open until the position has been sampled.
    os.environ.update(YENEY_QUEUE_FORMAT='flac-fixed', YENEY_QUEUE_PACING='off',
                      YENEY_CONVERTED_JOIN='exact' if case == 'joined' else 'separate')
    with ThreadingHTTPServer(('127.0.0.1', 9000), Download) as server:
        server.case, server.delay, server.rate = case, 0, rate
        if case == 'wav':
            os.environ['YENEY_QUEUE_FORMAT'] = 'wav'
        if case == 'shutdown':
            server.delay = 15
        server.prefix = int(rate * 4 * (22.5 if control else delay + .75))
        server.seeking, server.held, server.release = (threading.Event() for _ in range(3))
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        bridge = model = None
        try:
            pair = case in ('next', 'end', 'unmoved')
            bridge = Binary(rates=(rate, rate) if pair else (rate,), native_flac=server)
            speaker = bridge.sonos
            model = FiniteDeviceAudio(speaker, progressive=True, prefetch=False)
            speaker.device_audio = model
            speaker.hires_moves = True
            model.start()
            server.frames = frame_offsets(bridge.base / '0.flac')
            if case:
                from hires_controls import exercise
                exercise(bridge, model, case)
            else:
                check_move(bridge, model, delay, target, control)
        except Exception:
            if bridge:
                print((bridge.base / 'bridge.log').read_text()[-5000:])
            raise
        finally:
            if case == 'shutdown' and bridge:
                bridge.close()
                assert (bridge.base/'bridge.log').read_text().count('main joined player') == 1
                bridge = None
            server.release.set()
            server.shutdown()
            worker.join()
            if model:
                model.close()
            if bridge:
                bridge.close()



if __name__ == '__main__':
    run()
    for rate in (88200, 96000, 176400, 192000):
        for delay in (1, 3):
            for target in (2.4, 12, 21.6):
                run(rate, delay, target)
