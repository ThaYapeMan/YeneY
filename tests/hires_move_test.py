# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Hold the original download while the app moves beyond the stored prefix."""
import os
from pathlib import Path
import shutil
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from queue_binary_test import Binary, Device, request
from queue_sonos_fake import FiniteDeviceAudio
from sonos_app import App
from served_queue_audio import RowReader
from second_reader_test import offsets as frame_offsets


class Download(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        # Observe when the next file is fetched, before serving its first byte.
        if self.path == '/music/2/download':
            self.server.successor = time.monotonic()
        body = self.server.bodies[int(self.path.split('/')[2])-1]
        seek = self.headers.get('TimeSeekRange.dlna.org')
        if seek:
            frame = int(float(seek[4:-1])*getattr(self.server, "rate", 96000))//4096
            if self.server.case == 'fallback':
                frame = len(self.server.frames)-2
            body = body[self.server.frames[frame]:]
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        try:
            if not self.server.held.is_set():
                self.server.held.set()
                limit = getattr(self.server, "prefix", 2000000)  # Hold a rate-specific prefix.
                self.wfile.write(body[:limit])
                self.server.release.wait(15)
                body = body[limit:]
            elif self.headers.get('TimeSeekRange.dlna.org'):
                self.server.seeking.set()
                # Stall just the file writer, leaving target requests free.
                if self.server.case == "production" and float(seek[4:-1]) < 7:
                    self.server.writing.set()
                    self.server.release.wait(3)
                # Next interrupts the writer before automatic successor credit.
                if self.server.case == "next" and float(seek[4:-1]) < 5:
                    self.server.release.wait(2)
                if self.server.delay:
                    self.server.release.wait(self.server.delay)
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass


class LateAudio(FiniteDeviceAudio):
    def transitioning(self):
        # A single sample consumed here exposed the old shifted comparison.
        self.stamp -= 1 / self.row.header.rate
        super().transitioning()


def compare_pcm(bridge, case, received, stored, sample, offset):
    # The temporary fixture disappears at shutdown. Preserve both sides and
    # the original source so an independent decode can identify the bad one.
    if received == stored:
        return
    root = Path(__file__).resolve().parents[1] / '.test-cache' / 'timing-04'
    folder = root / f'difference-{case}-{time.time_ns()}'
    folder.mkdir(parents=True)
    (folder / 'received').write_bytes(received)
    (folder / 'stored').write_bytes(stored)
    shutil.copyfile(bridge.base / '0.flac', folder / 'source.flac')
    common = min(len(received), len(stored))
    first = next((i for i in range(common) if received[i] != stored[i]), common)
    detail = (f'received={len(received)} stored={len(stored)} first={first} '
              f'block={sample // 256} sample={sample} wire={offset}')
    lines = (bridge.base / 'bridge.log').read_text().splitlines()
    (folder / 'details').write_text(detail + '\n' + '\n'.join(
        line for line in lines if 'queue second' in line))
    raise AssertionError(f'{detail} evidence={folder}')


def check_move_block(bridge, case, uri, header, first, received):
    # Use the same decoded block coordinates after the original row completes.
    offset, sample = header.frame_range(first)
    client, response = request(uri, byte_range=f'bytes={offset}-')
    try:
        reference = RowReader(response, header, sample)
        compare_pcm(bridge, case, received, reference.read_pcm(len(received)), sample, offset)
    finally:
        response.close()
        client.close()


def run(case="move"):
    os.environ["YENEY_QUEUE_FORMAT"] = "flac-fixed"
    os.environ["YENEY_QUEUE_PACING"] = "on" if case in ("controls", "catchup") else "off"
    with ThreadingHTTPServer(('127.0.0.1', 9000), Download) as server:
        server.case = case
        if case == "joined":
            os.environ["YENEY_CONVERTED_JOIN"] = "exact"
        else:
            os.environ["YENEY_CONVERTED_JOIN"] = "separate"
        server.seeking = threading.Event()
        server.delay = {"late": .45, "shutdown": 15}.get(case, 0)
        server.held = threading.Event()
        server.release = threading.Event()
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        bridge = model = None
        try:
            bridge = Binary(rates=(96000, 96000), native_flac=server)
            speaker = bridge.sonos
            audio = LateAudio if case == "late" else FiniteDeviceAudio
            model = audio(speaker, progressive=True, prefetch=False)
            speaker.device_audio = model
            speaker.hires_moves = True
            model.start()
            bridge.until(lambda: server.held.is_set() and model.frame > 0, 6)
            start_play = time.monotonic()
            server.frames = frame_offsets(bridge.base/'0.flac')
            if case == "stored":
                server.release.set()
                bridge.until(lambda: bridge.packets("STMd"))
            # Start the timed drags between 500 ms polling cycles. Starting
            # on a cycle races the two-second STAT check against the SOAP
            # read that first observes 19 s after the 500 ms transition.
            lead = 2.25 if case in ("stored", "move") else 2
            time.sleep(max(0, lead - (time.monotonic()-start_play)))

            if case == "shutdown":
                # Keep the second download waiting for body bytes through SIGTERM.
                client, response = request(bridge.items()[0]['uri'], byte_range='bytes=5214208-')
                try:
                    assert server.seeking.wait(2)
                    bridge.close()
                    lines = (bridge.base/'bridge.log').read_text()
                    bridge = None
                    assert lines.count("yeney: main joined player") == 1
                    assert "queue second occurrence=" in lines
                    print("PASS ordered shutdown with an active second reader")
                finally:
                    response.close()
                    client.close()
                return

            def send(command):
                action, _, target = command.partition(" ")
                args = dict(InstanceID="0")
                if action == "SeekTime":
                    action = "Seek"
                    args.update(Unit="REL_TIME", Target=target)
                device = object.__new__(Device)
                device.server = speaker
                assert device.action("AVTransport", action, args) == ({}, None)

            app = App(send)
            uri = bridge.items()[0]['uri']
            edits = len(speaker.edit_events)
            def log():
                return (bridge.base/'bridge.log').read_text()

            if case == "catchup":
                # Keep the Range open while the original passes it and finishes.
                with model.audio_lock:
                    app.drag(10)
                    assert server.seeking.is_set()
                    server.release.set()
                    bridge.until(lambda: bridge.packets("STMd"), 5)
                    assert "queue second occurrence=" not in log()
                    sample = model.frame
                    data = model.row.read_pcm(6*48000)
                    offset, first = model.row.header.frame_range(sample)
                    client, response = request(uri, byte_range=f'bytes={offset}-')
                    try:
                        reference = RowReader(response, model.row.header, first)
                        assert len(data) == 6*48000 and data == reference.read_pcm(len(data))
                    finally:
                        response.close()
                        client.close()
                print("PASS store caught up during the range")
                return

            if case == "controls":
                # Pace the speaker connection so later moves cancel live readers.
                for target in (10, 16, 8, 2, 20):
                    with model.audio_lock:
                        app.drag(target)
                        assert model.row.buffer
                        assert speaker.position["TrackURI"] == uri
                        assert abs(model.frame / 48000 - target) < .1
                    if target == 8:
                        app.press("pause")
                        assert speaker.transport_state == "PAUSED_PLAYBACK"
                        app.press("play")
                        assert speaker.transport_state == "PLAYING"
                assert not server.release.is_set()
                assert len(speaker.edit_events) == edits
                app.press("next")
                bridge.until(lambda: speaker.position["Track"] == "2" and model.current is bridge.items()[1])
                bridge.until(lambda: len(bridge.packets("STMs")) == 2, 5)
                assert bridge.commands.count("playlist index 1") == 1
                server.release.set()
                assert not speaker.errors
                print("PASS forward/back, stored return, last five seconds, pause/play, Next")
                return

            timer = threading.Timer(1, server.release.set)
            timer.start()
            start = time.monotonic()
            with model.audio_lock:
                app.drag(18)
                # The remaining buffer can already be shorter than the block.
                header = model.row.header
                first, received = model.move_block
                assert received and header.samples == 24*48000
                assert speaker.position["RelTime"] == "00:00:18"
            elapsed = time.monotonic()-start
            if case in ("move", "stored"):
                time.sleep(max(0, start+2-time.monotonic()))
                position = bridge.elapsed()
                print(case, "elapsed_ms", position, "speaker", speaker.position["RelTime"], flush=True)
                assert position == 19000, position
                assert bridge.items()[0]['uri'] == uri and len(speaker.edit_events) == edits
            timer.join()
            bridge.until(lambda: bridge.packets("STMd"), 6)
            check_move_block(bridge, case, uri, header, first, received)
            if case == "fallback":
                assert "asks=4" in log() and "end=store-fallback" in log()
                assert elapsed >= 1
                return
            if case == "joined":
                assert "reason=joined" in log() and not server.seeking.is_set()
                assert elapsed >= 1
                return
            print('first_ms', elapsed*1000, model.requests, flush=True)
            if case == "late":
                offsets = [entry[2] for entry in model.requests if entry[2]]
                assert offsets == [5214208, 5197824, 5230592], offsets
                assert len(model.probe_data) == 2
                bridge.until(lambda: "concurrent=3" in (bridge.base/"bridge.log").read_text(), 3)
                for pos, data in model.probe_data.items():
                    client, response = request(bridge.items()[0]['uri'], byte_range=f'bytes={pos}-')
                    assert len(data) == 1024 and response.read(1024) == data
                    response.close()
                    client.close()
                return
            assert elapsed <= .250, f'first body took {elapsed*1000:.1f} ms'
            if case == "stored":
                assert not server.seeking.is_set()
            if case == "move":
                assert server.seeking.is_set()
                bridge.until(lambda: speaker.position["Track"] == "2", 7)
                bridge.until(lambda: len(bridge.packets("STMs")) == 2, 4)
                assert not speaker.errors
                assert len(bridge.packets("STMs")) == 2
                print("PASS natural successor, two starts", flush=True)
        finally:
            server.release.set()
            server.shutdown()
            worker.join()
            if model:
                model.close()
            if bridge:
                bridge.close()
                print(*[line for line in (bridge.base/"bridge.log").read_text().splitlines() if "queue second" in line], sep="\n")


if __name__ == '__main__':
    for case in ("stored", "move", "late", "fallback", "joined", "controls", "catchup"):
        run(case)
