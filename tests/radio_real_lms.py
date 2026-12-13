# Copyright (c) 2026 Jaap van Vliet
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Endless loopback radio with ICY titles and a real LMS."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import subprocess
import threading
import time


class Station(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.send_response(200)
        self.send_header('Content-Type', 'audio/mpeg')
        self.send_header('icy-name', 'Test Radio')
        self.send_header('icy-br', '128')
        if self.headers.get('Icy-MetaData') == '1':
            self.send_header('icy-metaint', '8192')
        self.end_headers()

    def do_GET(self):
        self.do_HEAD()
        audio = self.server.audio
        offset = 0
        start = time.monotonic()
        try:
            while not self.server.done.is_set():
                pos = offset % len(audio)
                self.wfile.write(audio[pos:pos + 8192] + audio[:max(0, pos + 8192 - len(audio))])
                if self.headers.get('Icy-MetaData') == '1':
                    title = 'Morning' if offset < 240000 else 'Evening'
                    block = f"StreamTitle='{title}';".encode().ljust(32, b'\0')
                    self.wfile.write(b'\x02' + block)
                offset += 8192
                self.server.done.wait(start + offset / 16000 - time.monotonic())
        except (BrokenPipeError, ConnectionResetError):
            pass


def listen(g):
    sonos, base = g['sonos'], g['base']
    g['wait'](lambda: getattr(sonos, 'stream_audio', b''), 12, 'first radio bytes')
    start = last = time.monotonic()
    size = 0
    longest = 0
    while time.monotonic() - start < 32:
        time.sleep(.1)
        now = time.monotonic()
        longest = max(longest, now - last)
        if len(sonos.stream_audio) > size:
            size, last = len(sonos.stream_audio), now
        assert longest < 2, (longest, size)
        assert sonos.transport_state == 'PLAYING'
    state = json.loads((base / ('stream-pacing-' + b'Study'.hex() + '.json')).read_text())
    assert state['playback']['path'] == 'stream' and state['playback']['reason'] == 'remote-source'
    assert state['dropped'] == state['overwrites'] == 0
    assert not sonos.actions('AddURIToQueue')
    pcm = subprocess.check_output(['ffmpeg', '-v', 'error', '-f', 'flac', '-i', 'pipe:0',
                                   '-f', 's16le', 'pipe:1'], input=sonos.stream_audio)
    assert len(pcm) >= 30 * 44100 * 4 and any(pcm)
    print(f'PASS continuous radio {now-start:.2f}s, {size} bytes, longest gap {longest:.3f}s, '
          f'{len(pcm)//4} stereo frames, no queue additions', flush=True)


def check_titles(g):
    log = (g['base'] / 'bridge.log').read_text()
    packets = g['tap'].records
    assert any(p['op'] == 'cont' and bytes.fromhex(p['body'])[:4] == (8192).to_bytes(4, 'big')
               for p in packets)
    first = log.index('| Title  Morning')
    assert log.index('| Title  Evening') > first
    for title in ('Morning', 'Evening'):
        assert any(p['op'] == 'META' and title.encode() in bytes.fromhex(p['body']) for p in packets)
    assert 'current_title:Evening' in g['cli']('status 0 1 tags:alKudVTc', g['mac'])
    print('PASS ICY interval 8192, player META and room display Morning -> Evening', flush=True)


def run(g):
    cli, mac = g['cli'], g['mac']
    audio = subprocess.check_output([
        'ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'sine=frequency=440:duration=50',
        '-ac', '2', '-codec:a', 'libmp3lame', '-b:a', '128k', '-write_xing', '0',
        '-id3v2_version', '0', '-f', 'mp3', 'pipe:1'])
    with ThreadingHTTPServer(('127.0.0.1', 0), Station) as station:
        station.audio = audio
        station.done = threading.Event()
        thread = threading.Thread(target=station.serve_forever)
        thread.start()
        try:
            cli('playlist clear', mac)
            cli(f'playlist add http://127.0.0.1:{station.server_port}/radio.mp3', mac)
            cli('play', mac)
            listen(g)
            check_titles(g)
        finally:
            station.done.set()
            station.shutdown()
            thread.join()
            cli('stop', mac)
