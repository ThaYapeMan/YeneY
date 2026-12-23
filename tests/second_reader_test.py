# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Serve generated FLAC frames through the public LMS time request shape."""
import random
import re
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


def offsets(path):
    # The FLAC analyzer reports the byte offset of every source frame.
    analysis = subprocess.check_output(['flac', '-sac', path])
    return [int(n) for n in re.findall(rb'frame=\d+\s+offset=(\d+)', analysis)]


class Download(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        assert self.path == '/music/1/download'
        start = 0
        seek = self.headers.get('TimeSeekRange.dlna.org')
        if seek:
            frame = int(float(seek[4:-1])*self.server.rate)//4095
            # One late landing per file forces a retry from an earlier frame.
            if self.server.late:
                self.server.late = False
                frame += 10
            start = self.server.frames[frame]
        body = memoryview(self.server.body)[start:]
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass


def compare(rate, bits):
    with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(('127.0.0.1', 0), Download) as server:
        path = Path(tmp)/'input.flac'
        samples = rate*25+17
        data = random.Random(rate).randbytes(samples*bits//4)
        subprocess.run(['flac', '-s', '--force-raw-format', '--endian=little', '--sign=signed',
                        '--channels=2', '--bps='+str(bits), '--sample-rate='+str(rate),
                        '--blocksize=4095', '--lax', '-o', path, '-'], input=data, check=True)
        server.rate = rate
        server.frames = offsets(path)
        assert len(server.frames) == (samples+4094)//4095
        server.late = True
        server.body = path.read_bytes()
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            result = subprocess.run(['./build/second-reader-test', str(server.server_port), path,
                                     str(44100 if rate % 44100 == 0 else 48000), str(bits), tmp],
                                    stdout=subprocess.PIPE, text=True, timeout=40)
            if result.returncode:
                print(result.stdout[-1500:])
                result.check_returncode()
            assert 'asks=2' in result.stdout and 'store-fallback' not in result.stdout
            print(result.stdout.splitlines()[-1], flush=True)
        finally:
            server.shutdown()
            worker.join()


if __name__ == '__main__':
    compare(44100, 16)
    for rate in (44100, 88200, 96000, 176400, 192000):
        compare(rate, 24)
