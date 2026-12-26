# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Compare the stored row and its anonymous packed copy across LMS moves."""
import os
import subprocess
import threading
import time
from pathlib import Path
from http.server import ThreadingHTTPServer

from seek_decisions import assert_moves
from hires_lms_move_test import Binary, Download, FiniteDeviceAudio, frame_offsets, lms_time
from queue_binary_test import request


def packed(bridge):
    # The packer writes an O_TMPFILE. Read a snapshot only once FLAC verifies it.
    for fd in Path(f'/proc/{bridge.proc.pid}/fd').iterdir():
        try:
            if not os.readlink(fd).endswith(' (deleted)'):
                continue
            data = fd.read_bytes()
        except FileNotFoundError:
            continue
        if data.startswith(b'fLaC') and subprocess.run(
                ['flac', '-t', '-s', '-'], input=data, stderr=subprocess.DEVNULL).returncode == 0:
            return data


def copies(bridge, uri):
    # Once sealed, the original fixed URL can only serve stored samples.
    bridge.until(lambda: 'row complete occurrence=1 ' in (bridge.base/'bridge.log').read_text())
    client, response = request(uri)
    try:
        assert response.status == 200
        fixed = response.read()
    finally:
        client.close()
    bridge.until(lambda: packed(bridge), 8)
    # The store spills 24-bit history in frame order, separate from the wire.
    history = sorted((bridge.base/'queue').rglob('1-*.flac'),
                     key=lambda path: int(path.stem.split('-')[1]))
    assert history and history[0].name == '1-0.flac'
    pcm = subprocess.check_output(['flac', '-sdc', '--force-raw-format', '--endian=little',
                                   '--sign=signed', *history])
    assert len(pcm) == 24 * (44100 if bridge.rates[0] % 44100 == 0 else 48000) * 6
    return fixed, packed(bridge), pcm


def exercise(bridge, model, moves):
    # Delay the resumed writer so the second move arrives during production.
    server = bridge.native_flac
    server.frames = frame_offsets(bridge.base / '0.flac')
    bridge.until(lambda: model.frame > 0, 10)
    uri = bridge.items()[0]['uri']
    for target in moves:
        count = len(bridge.sonos.actions('Seek'))
        lms_time(bridge, target)
        bridge.until(lambda: len(bridge.sonos.actions('Seek')) > count, 4)
        assert bridge.items()[0]['uri'] == uri
        assert server.writing.wait(1)
        assert 'row complete occurrence=1 ' not in (bridge.base/'bridge.log').read_text()
        time.sleep(.15)
    # Each received start must open exactly one connection, including when
    # the room finishes selecting before the player checks for deferral.
    assert len(bridge.packets('STMc')) == 1 + len(moves)
    server.release.set()
    # Count after sealing to include repeated reconciliation during production.
    result = copies(bridge, uri)
    assert_moves(bridge.base, [(target, 'kept') for target in moves])
    return result


def run(rate, moves):
    # Force the first GET before production finishes, also for the control.
    os.environ.update(YENEY_QUEUE_FORMAT='flac-fixed-packed', YENEY_QUEUE_PACING='off',
                      YENEY_CONVERTED_JOIN='separate')
    with ThreadingHTTPServer(('127.0.0.1', 9000), Download) as server:
        server.case, server.delay, server.rate = 'production', 0, rate
        server.writing = threading.Event()
        server.seeking, server.held, server.release = (threading.Event() for _ in range(3))
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        bridge = model = None
        try:
            bridge = Binary(rates=(rate,), native_flac=server)
            speaker = bridge.sonos
            model = FiniteDeviceAudio(speaker, progressive=True, prefetch=False)
            speaker.device_audio = model
            speaker.hires_moves = True
            model.start()
            return exercise(bridge, model, moves)
        finally:
            server.release.set()
            server.shutdown()
            worker.join()
            if model:
                model.close()
            if bridge:
                bridge.close()


if __name__ == '__main__':
    for rate in (88200, 96000, 176400, 192000):
        control = run(rate, ())
        for moves in ((18,), (10, 18, 1)):
            result = run(rate, moves)
            assert result[0] == control[0], (rate, moves, 'stored')
            assert result[1] == control[1], (rate, moves, 'packed')
            assert result[2] == control[2], (rate, moves, 'history')
            print('identical', rate, moves, 'fixed packed PCM bytes', *map(len, result), flush=True)
