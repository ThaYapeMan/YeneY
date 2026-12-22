"""Exercise the inactive probe with timing publication disabled."""
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
from contextlib import contextmanager
from http.server import ThreadingHTTPServer
import os
from pathlib import Path
from queue import Empty, Queue
import re
import subprocess
from tempfile import TemporaryDirectory
import threading
import time

from timing_probe_http_test import ROOT, Speaker


class ProbeRoom:
    def __init__(self, process):
        self.process = process
        self.lines = Queue()
        self.log = []
        self.reader = threading.Thread(target=self.read_output)
        self.reader.start()

    def read_output(self):
        for line in self.process.stdout:
            self.log.append(line)
            self.lines.put(line)

    def wait(self, pattern, timeout=1):
        deadline = time.monotonic() + timeout
        try:
            while True:
                line = self.lines.get(timeout=max(0, deadline - time.monotonic()))
                if match := re.search(pattern, line):
                    return match
        except Empty:
            raise AssertionError(f'missing {pattern!r}\n{"".join(self.log)}') from None

    def send(self, command):
        self.process.stdin.write(command)
        self.process.stdin.flush()


@contextmanager
def room(last, binary=ROOT / 'build/timing-probe-http-test', publish=False, prior=False):
    with (TemporaryDirectory(prefix='yeney-probe-', dir=os.environ.get('TMPDIR') or '/var/tmp') as state,
          ThreadingHTTPServer(('127.0.0.1', 0), Speaker) as server):
        server.mode = last
        server.lock = threading.Lock()
        server.count = {}
        server.requests = []
        server.started = time.monotonic()
        thread = threading.Thread(target=server.serve_forever, kwargs={'poll_interval': 0.02})
        thread.start()
        if prior:
            udn = b'study'.hex()
            (Path(state) / f'drift-{udn}.state').write_text(f'1 0 1 {int(time.time())}\n')
        env = dict(os.environ, STATE_DIRECTORY=state, YENEY_TIMING_PROBE='1', YENEY_TIMING_RAW='1',
                   YENEY_TIMING_PRIOR=str(int(prior)), YENEY_TIMING_PUBLISH=str(int(publish)),
                   YENEY_PLAYBACK_MODE='queue' if last == 'idle' else 'stream')
        try:
            with subprocess.Popen([str(binary), str(server.server_port), 'transition', last],
                                  env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True) as process:
                probe = ProbeRoom(process)
                try:
                    if last == 'idle':
                        probe.wait(r'^WORKER$', timeout=5)
                        workers = [path for path in Path(f'/proc/{process.pid}/task').iterdir()
                                   if int(path.name) != process.pid]
                        assert len(workers) == 1, workers
                        probe.worker_status = workers[0] / 'status'
                        probe.send('d')
                    probe.wait(r'^READY$', timeout=5)
                    yield probe, server
                finally:
                    if process.poll() is None:
                        probe.send('x')
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                    probe.reader.join()
                assert process.returncode == 0, ''.join(probe.log)
        finally:
            server.shutdown()
            thread.join()


def first_request(probe):
    probe.send('g')
    start = float(probe.wait(r'^CHANGE g ([0-9.]+)$')[1])
    sent = float(probe.wait(r'timing-raw .*send_mono=([0-9.]+)')[1])
    return sent - start


def switches(path):
    status = path.read_text()
    return sum(int(count) for count in re.findall(r'^(?:non)?voluntary_ctxt_switches:\s+(\d+)$',
                                                  status, re.MULTILINE))


def main():
    for last in ('playing', 'uri', 'coordinator', 'activity'):
        with room(last) as (probe, _):
            time.sleep(0.06)
            assert not any('timing-raw ' in line for line in probe.log), (last, probe.log)
            delay = first_request(probe)
            assert 0 <= delay < 0.2, (last, delay, probe.log)
            print(f'PASS first request with {last} last ({delay * 1000:.3f} ms)')
    with room('idle') as (probe, _):
        status = probe.worker_status
        initial = switches(status)
        time.sleep(0.6)
        count = switches(status) - initial
        # The old 2 ms sleep yields about 290 switches here. Allow up to
        # eight scheduler preemptions in a room with no eligibility updates.
        assert count <= 8, count
    joined = float(probe.wait(r'^JOIN ([0-9.]+)$')[1])
    assert joined < 0.2, joined
    print(f'PASS idle queue probe ({count} context switches in 0.6 s, join {joined * 1000:.3f} ms)')


if __name__ == '__main__':
    main()
