# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Status retrieval must not delay the first playing row."""
import time
from link_pages import CASES, status
from queue_binary_test import Binary, Device

original = Device.do_GET


def serve(handler):
    # Leave ordinary device discovery intact.
    if handler.path.startswith('/status/'):
        handler.server.probes.append(handler.path)
        return status(handler, handler.server.pages)
    return original(handler)


def start(case):
    def configure(speaker):
        speaker.pages, speaker.probes = case, []

    begin = time.monotonic()
    h = Binary(rates=(44100,), seconds=5, configure_speaker=configure)
    try:
        h.state(1)
        h.until(lambda: len(h.packets('STMs')) == 1 and h.sonos.transport_state == 'PLAYING')
        elapsed = time.monotonic()-begin
        time.sleep(2.1)
        lines = [s for s in (h.base/'bridge.log').read_text().splitlines() if 'speaker link ' in s]
        print('start', elapsed, lines, h.sonos.probes, flush=True)
        return elapsed, lines, sorted(h.sonos.probes)
    finally:
        h.close()


Device.do_GET = serve
normal, silent = start(CASES[1]), start(CASES[-1])
assert silent[0] < normal[0]+1
assert normal[1] == ['yeney: speaker link type=wifi band=5GHz channel=56 mhz=5280']
assert silent[1] == ['yeney: speaker link type=unknown']
assert normal[2] == silent[2] == ['/status/proc/ath_rincon/status', '/status/wireless']
