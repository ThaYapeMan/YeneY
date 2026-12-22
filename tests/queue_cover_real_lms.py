# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Artwork and enqueue metadata through a scanned LMS and a loopback speaker."""
import hashlib
import http.client
import json
import re
import struct
import time
from urllib.parse import urlsplit
import zlib


def make_cover(path):
    def chunk(name, body):
        return struct.pack('!I', len(body)) + name + body + struct.pack('!I', zlib.crc32(name + body))
    path.write_bytes(
        b'\x89PNG\r\n\x1a\n'
        + chunk(b'IHDR', struct.pack('!IIBBBBB', 80, 80, 8, 2, 0, 0, 0))
        + chunk(b'IDAT', zlib.compress((b'\0' + bytes([160, 50, 20]) * 80) * 80))
        + chunk(b'IEND', b'')
    )


def run(context, scenario):
    cli, mac, wait, items, packets, sonos, proxy, base, ids, root = (
        context[key] for key in ('cli', 'mac', 'wait', 'items', 'packets', 'sonos',
                                 'proxy', 'base', 'window_ids', 'ROOT'))
    log = base / 'bridge.log'
    capture = {}

    def record(label):
        with sonos.lock:
            capture[label] = {
                'speaker': [(service, action, args) for action, args, service, _ in sonos.requests],
                'rows': list(sonos.items),
            }
        capture[label]['lms'] = [entry['request'] for entry in proxy.records]
        (base / 'cover-navigation.json').write_text(json.dumps(capture, indent=2))

    def load(tracks):
        cli('playlistcontrol cmd:load track_id:' + ','.join(tracks), mac)
        wait(lambda: len(items()) == len(tracks) and packets('STMs'), 15, 'album published')

    if scenario == 'missing':
        load([ids[0], ids[4]])
        covered, missing = items()
        assert covered['metadata']['albumArtURI'] == f'http://127.0.0.1:9000/music/{ids[0]}/cover.jpg'
        resource = urlsplit(missing['uri'])
        mark = urlsplit(missing['metadata']['albumArtURI'])
        assert mark.netloc == resource.netloc
        assert mark.path == '/images/pulseaudio.png' and mark.query == 'id=2.13.2'
        connection = http.client.HTTPConnection(mark.netloc, timeout=5)
        try:
            connection.request('GET', mark.path + '?' + mark.query)
            response = connection.getresponse()
            body = response.read()
            assert response.status == 200 and response.getheader('Content-Type') == 'image/png'
        finally:
            connection.close()
        assert body == (root / 'src/upnp/icon.png').read_bytes()
        print(f'PASS queue speaker GET {mark.geturl()} HTTP {response.status}, '
              f'{len(body)} bytes sha256={hashlib.sha256(body).hexdigest()} equals src/upnp/icon.png',
              flush=True)
        record('mixed')
        for action, args, _, _ in sonos.requests:
            if action == 'AddURIToQueue':
                print(action, args['EnqueuedURIMetaData'], flush=True)
            elif action == 'AddMultipleURIsToQueue':
                for didl in re.findall(r'<DIDL-Lite\b.*?</DIDL-Lite>', args['EnqueuedURIsMetaData']):
                    print(action, didl, flush=True)
        return

    assert scenario == 'navigation', scenario
    covered_ids = ids[:4]
    load(covered_ids)
    original = items()
    assert [row['metadata'].get('albumArtURI') for row in original] == [
        f'http://127.0.0.1:9000/music/{track}/cover.jpg' for track in covered_ids]
    record('start')

    def check_navigation(label, command, index, kind):
        start = len(log.read_text())
        cli(command, mac)
        wait(lambda: f'kind={kind}' in log.read_text()[start:], 15, label)
        wait(lambda: sonos.position['TrackURI'] == original[index]['uri'], 5, label + ' row')
        assert items() == original, label
        record(label)
        print(f'PASS covered album {label}: original rows retained', flush=True)

    # Move the loopback renderer's position through the track as a speaker would.
    for second in range(1, 24):
        time.sleep(1)
        with sonos.lock:
            sonos.position['RelTime'] = f'00:00:{second:02}'
    mark = len(log.read_text())
    context['select_item'](1)
    wait(lambda: 'kind=natural' in log.read_text()[mark:], 12, 'natural change')
    wait(lambda: sonos.position['TrackURI'] == original[1]['uri'], 5, 'natural successor')
    assert items() == original
    record('natural')
    print('PASS covered album natural change: original rows retained', flush=True)
    check_navigation('Next', 'playlist index +1', 2, 'next')
    check_navigation('Back', 'playlist index -1', 1, 'previous')
    check_navigation('seek', 'time 10', 1, 'seek')
