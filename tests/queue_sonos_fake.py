"""Queue controller + real finite HTTP store against a loopback Sonos coordinator."""
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import copy
import random
import re
import os
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import queue
import shlex
import struct
import subprocess
import tempfile
tempfile.tempdir = (os.environ.get('TMPDIR') or '/var/tmp')
import threading
import time
import unittest
from unittest.mock import Mock
from types import SimpleNamespace
from urllib.parse import urlsplit
import xml.etree.ElementTree as ET
from xml.sax.saxutils import escape, quoteattr

from served_queue_audio import RowHeader, RowReader

ROOT = Path(__file__).resolve().parents[1]
SOAP = 'http://schemas.xmlsoap.org/soap/envelope/'
SERVICES = {name: ('urn:schemas-sonos-com:service:Queue:1' if name == 'Queue' else
                  'urn:schemas-upnp-org:service:'+name+':1')
            for name in ('AVTransport', 'Queue', 'ContentDirectory', 'ZoneGroupTopology','RenderingControl')}
PATHS = {name: '/advertised/'+name for name in SERVICES}


def didl(entries, saved=False):
    body = ''
    for item in entries:
        if saved:
            body += ('<container id='+quoteattr(item['id'])+'><dc:title>'+escape(item['title'])+
                     '</dc:title><dc:date>'+item['date']+'</dc:date></container>')
        else:
            body += '<item><res>'+escape(item['uri'])+'</res></item>'
    return ('<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" '
            'xmlns:dc="http://purl.org/dc/elements/1.1/">'+body+'</DIDL-Lite>')


class Position(dict):
    """A playing renderer advances even while the bridge is executing SOAP."""
    def __init__(self, owner, value):
        self.owner = owner
        self.stamp = time.monotonic()
        self.subsecond_ms = 0
        super().__init__(value)

    def playing_elapsed(self):
        api = getattr(self.owner, 'local_api_clock', None)
        origin = max(self.stamp, api.buffering_until) if api and api.shape == 'capture' else self.stamp
        return max(0, time.monotonic()-origin)

    def milliseconds(self):
        value = super().__getitem__('RelTime')
        seconds = sum(int(v)*w for v, w in zip(value.split(':'), (3600, 60, 1)))
        return seconds * 1000 + self.subsecond_ms + (self.playing_elapsed() * 1000
            if getattr(self.owner, 'realtime', False) and self.owner.transport_state == 'PLAYING' else 0)

    def __getitem__(self, key):
        value = super().__getitem__(key)
        if key == 'RelTime' and getattr(self.owner, 'realtime', False) and self.owner.transport_state == 'PLAYING':
            seconds = sum(int(v)*w for v, w in zip(value.split(':'), (3600, 60, 1)))
            seconds += int(self.playing_elapsed() + self.subsecond_ms / 1000)
            return f'{seconds//3600:02}:{seconds//60%60:02}:{seconds%60:02}'
        return value

    def __setitem__(self, key, value):
        if key == 'RelTime':
            self.stamp = time.monotonic()
            self.subsecond_ms = 0
        super().__setitem__(key, value)

    def latch_milliseconds(self, value):
        seconds = int(value / 1000)
        self['RelTime'] = f'{seconds//3600:02}:{seconds//60%60:02}:{seconds%60:02}'
        self.subsecond_ms = value - seconds * 1000

class ReadLoss:
    # Separate sequences keep WebSocket polling independent of SOAP scheduling.
    def __init__(self, seed, percent):
        self.percent = percent
        self.draw = {kind: random.Random(seed+i) for i, kind in enumerate(('soap', 'ws'))}
        self.reads = []

    def miss(self, kind, action):
        missed = self.draw[kind].randrange(100) < self.percent
        self.reads.append((time.monotonic(), kind, action, missed))
        return missed


class Coordinator(ThreadingHTTPServer):
    daemon_threads = True
    def __init__(self, address=('127.0.0.1', 0), handler=None):
        super().__init__(address, handler or Handler)
        self.closing = False
        self.realtime = os.environ.get('YENEY_REAL_LMS_NAV_INVARIANTS') == '1'
        self.echo_edits = True
        self.event_sequence = 0
        self.event_lock = threading.Lock()
        self.edit_events = []
        self.echo_queue = queue.Queue()
        self.echo_stop = threading.Event()
        def deliver_edits():
            while not self.echo_stop.is_set():
                try:fields = self.echo_queue.get(timeout=.05)
                except queue.Empty:continue
                # Real event delivery can lag SOAP and the following seek.
                if self.echo_stop.wait(getattr(self, 'echo_delay', .08)):break
                try:
                    if fields['TransportState'] == 'PLAYING':
                        self.notify_transport(dict(fields, TransportState='TRANSITIONING'))
                    self.notify_transport({k:fields[k] for k in ('NumberOfTracks', 'CurrentTrack')})
                    self.notify_transport(fields)
                except Exception as error:
                    self.errors.append('queue edit GENA: '+repr(error))
                    return
        self.echo_worker = threading.Thread(target=deliver_edits)
        self.echo_worker.start()
        self.lock = threading.RLock()
        self.original = [{'uri': 'http://foreign.invalid/original.flac'}]
        self.items = copy.deepcopy(self.original)
        self.saved = [dict(id='SQ:1', title='Unrelated favorite', date='2026-10-17T12:00:00Z')]
        self.saved += [dict(id='SQ:'+str(i+2), title=f'Before YeneY 2026-10-18 12:{i:02}',
                            date=f'2026-10-18T12:{i:02}:00Z') for i in range(7)]
        self.update, self.saved_update, self.next_id = 20, 1, 9
        self.crossfade, self.playing, self.uri = True, False, ''
        self.volume=23
        self.position = dict(Track='0', TrackURI='', RelTime='00:00:00')
        self.transport_state = 'STOPPED'
        self.play_mode = 'NORMAL'
        self.requests, self.errors, self.snapshots = [], [], {}
        self.audible_reads = []
        self.audible_bodies = []
        self.audible_actions = []
        self.item_ids = {}
        self.soap_delay = 0
        self.silent_from = self.silent_until = 0
        self.silence_scope = ''
        self.silence_action = None
        self.silence_once = False
        self.silence_misses = []
        self.read_fault_once = None
        self.fail_save = self.hide_save = self.race_add = self.ignore_crossfade = self.race_page = False
        self.last_save, self.verified_save = None, False
        self.busy, self.max_busy, self.grouped = 0, 0, False
        self.worker = threading.Thread(target=self.serve_forever)
        self.worker.start()
        self.local_api = None
        if os.environ.get('YENEY_FAKE_WEBSOCKET') == '1':
            from sonos_websocket_fake import LocalApi
            self.local_api = LocalApi(self)

    @property
    def all_silent(self):
        return self.silence_scope == 'all' and self.silent_from <= time.monotonic() < self.silent_until

    def silence(self, seconds, scope='soap', *, after=0, action=None, once=False):
        with self.lock:
            self.silent_from = time.monotonic() + after
            self.silent_until = self.silent_from + seconds
            self.silence_scope, self.silence_action, self.silence_once = scope, action, once
            self.silence_misses.clear()
            return self.silent_from

    @property
    def transport_state(self):
        return getattr(self, '_transport_state', 'STOPPED')

    @transport_state.setter
    def transport_state(self, value):
        if self.loss and hasattr(self, '_position'):
            # Preserve the fractional renderer clock on pause and resume in the soak.
            self.position.latch_milliseconds(self.position.milliseconds())
        elif hasattr(self, '_position'):
            elapsed = self.position['RelTime']
            self.position['RelTime'] = elapsed
        self._transport_state = value

    @property
    def position(self):
        return self._position

    @position.setter
    def position(self, value):
        if not hasattr(self, 'position_history'):
            self.position_history = []
        previous = getattr(self, '_position', {}).get('TrackURI', '')
        if value['TrackURI'] != previous:
            self.position_history.append((time.monotonic(), value['TrackURI']))
        self._position = Position(self, value)

    def latency_profile(self, profile):
        """12 Nov Study journal: SOAP 7–45 ms; transport 200–450 ms.

        Device acceptance uses 30/400/50 ms SOAP/transition/GENA. Strict is
        the optional 600 ms SOAP stress model. Inherited leaves caller knobs
        and the original 80 ms echo unchanged.
        """
        if profile == 'inherited':
            return
        assert profile in ('device', 'strict'), profile
        self.soap_delay = self.all_soap_delay = .03 if profile == 'device' else .6
        self.transition_delay = .4 if profile == 'device' else 0
        self.echo_delay = .05 if profile == 'device' else .08

    def read_audio(self, seconds=None, *, action_at=None):
        uri = self.position['TrackURI']
        time.sleep(getattr(self, 'transition_delay', 0))
        offset = first = 0
        info = None
        if seconds or (seconds == 0 and uri.endswith('.flac')):
            if uri.endswith('.flac'):
                connection, response = request(uri, byte_range='bytes=0-122879')
                try:
                    assert response.status == 206
                    info = RowHeader.read(response)
                finally:
                    response.close()
                    connection.close()
                offset, first = info.frame_range(seconds * info.rate, speaker_seek=True)
                if first == info.samples:
                    return
            else:
                item = next(i for i in self.items if i['uri'] == uri)
                offset = 44 + seconds * int(item['resource']['sampleFrequency']) * 6
        connection, response = request(uri, byte_range=f'bytes={offset}-' if offset else None)
        try:
            assert response.status == (206 if offset else 200)
            if info or not offset:
                reader = RowReader(response, info, first)
                header = b'' if offset else reader.header.pcm_header
                first_byte = reader.read_pcm(1)
                stamp = time.monotonic()
                body = header + first_byte + reader.read_pcm(44 + 4096 - len(header) - 1)
            else:
                first_byte = response.read(1)
                stamp = time.monotonic()
                body = first_byte + response.read(44 + 4096 - 1)
            assert body
            self.audible_reads.append((stamp, uri, offset))
            self.audible_bodies.append(body)
            if action_at is not None:
                self.audible_actions.append((action_at, uri))
        finally:
            response.close()
            connection.close()

    def close(self):
        if self.local_api: self.local_api.close()
        if getattr(self,'device_audio',None):self.device_audio.close()
        self.echo_stop.set(); self.echo_worker.join(5)
        assert not self.echo_worker.is_alive()
        self.closing = True
        self.shutdown(); self.server_close(); self.worker.join()
        assert not self.errors, self.errors

    def notify_transport(self, fields=None):
        # Serialize SEQ and delivery across SOAP replies and explicit app actions.
        if fields is None:
            with self.lock:
                fields = dict(NumberOfTracks=str(len(self.items)),
                              CurrentTrack=self.position['Track'],
                              CurrentTrackURI=self.position['TrackURI'],
                              RelativeTimePosition=self.position['RelTime'],
                              AVTransportURI=self.uri, TransportState=self.transport_state)
        with self.event_lock:
            callback = getattr(self, 'callback', '')
            if not callback or self.closing or self.all_silent:return
            self.event_sequence += 1
            change = '<Event><InstanceID val="0">'+''.join(
                '<'+k+' val='+quoteattr(str(v))+'/>' for k,v in fields.items())+'</InstanceID></Event>'
            body = '<e:propertyset xmlns:e="urn:schemas-upnp-org:event-1-0"><e:property><LastChange>'+escape(change)+'</LastChange></e:property></e:propertyset>'
            u = urlsplit(callback)
            c = http.client.HTTPConnection(u.netloc, timeout=3)
            try:
                c.request('NOTIFY', u.path, body, headers={'NT':'upnp:event', 'NTS':'upnp:propchange',
                          'SID':'uuid:binary', 'SEQ':str(self.event_sequence)})
                r = c.getresponse();r.read();assert r.status == 200
            finally:c.close()

    def renumber_current(self):
        uri = self.position['TrackURI']
        if not uri:return
        for index,item in enumerate(self.items):
            if item['uri'] == uri:
                self.position['Track'] = str(index+1)
                return
        self.position = dict(Track='0', TrackURI='', RelTime='00:00:00')

    def add_foreign(self, uri='http://foreign.invalid/added-during-play.flac'):
        with self.lock:
            self.items.append({'uri': uri}); self.update += 1

    def prefetch_row(self, row):
        # Both rooms fetch the next prefix before changing the audible clock.
        uri = self.items[row - 1]['uri']
        connection, response = request(uri)
        try:
            assert response.status == 200 and RowReader(response).read_pcm(1)
        finally:
            response.close()
            connection.close()

    def finish_row(self):
        # The Study returns to row one stopped. Repeat uses the advertised
        # modes. For shuffle, use a reproducible reverse permutation.
        with self.lock:
            row = int(self.position['Track'])
            mode = self.play_mode
            order = list(range(1, len(self.items) + 1))
            if mode.startswith('SHUFFLE'):
                order[1:] = reversed(order[1:])
            if mode not in ('REPEAT_ONE', 'SHUFFLE_REPEAT_ONE'):
                next_index = order.index(row) + 1
                if next_index == len(order) and mode not in ('REPEAT_ALL', 'SHUFFLE'):
                    self.transport_state = 'STOPPED'
                row = order[next_index % len(order)]
            self.position = dict(Track=str(row), TrackURI=self.items[row - 1]['uri'], RelTime='00:00:00')

    # Only observations participate. Commands always reach the renderer.
    loss = None

    def lose_answers(self, action, count):
        # Arm only after admission to isolate an active room.
        with self.lock:
            self.lose_action, self.limit, self.missed = action, count, 0

    def actions(self, name):
        with self.lock:
            return [r for r in self.requests if r[0] == name]


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *_): pass

    def withhold_answer(self):
        # Discard the selected reply even if the room returns before its
        # request deadline. Hold the socket open until the client gives up.
        self.close_connection = True
        try:
            self.connection.settimeout(6)
            while self.connection.recv(4096):
                pass
        except OSError:
            pass

    def send(self, body, status=200):
        body = body.encode()
        self.send_response(status)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        try:
            self.end_headers(); self.wfile.write(body)
        except ConnectionError:
            if not self.server.closing:
                raise # live client failures still fail the fixture

    def do_GET(self):
        # Device discovery can also stall between headers and body.
        if self.server.all_silent or (getattr(self.server, 'lose_action', None) == 'device-description'
                                      and self.missing('device-description', time.monotonic())):
            self.withhold_answer()
            return
        try:
            assert self.path == '/description.xml'
            services = ''.join('<service><serviceType>'+urn+'</serviceType><controlURL>'+PATHS[name]+
                               '</controlURL></service>' for name, urn in SERVICES.items())
            self.send('<root><device><UDN>uuid:RINCON_TEST</UDN><serviceList>'+services+
                      '</serviceList></device></root>')
        except Exception as error:
            self.server.errors.append(repr(error)); self.send('', 500)

    def missing(self, action, now):
        # A partial response proves that an HTTP status alone cannot settle a read.
        s = self.server
        if s.loss and (action.startswith('Get') or action == 'Browse') and s.loss.miss('soap', action):
            self.send_response(200)
            self.send_header('Content-Length', '1024')
            self.end_headers()
            return True
        if action == getattr(s, 'lose_action', None) and s.missed < s.limit:
            s.missed += 1
            if action != 'Stop':
                self.send_response(200)
                self.send_header('Content-Length', '1024')
                self.end_headers()
            return True
        return s.silent_from <= now < s.silent_until and (
                    not s.silence_action or action == s.silence_action) and (
                    not s.silence_once or not s.silence_misses)

    def do_POST(self):
        s = self.server
        with s.lock:
            s.busy += 1; s.max_busy = max(s.max_busy, s.busy)
        try:
            time.sleep(.001)  # reveal overlapping controller RPCs without slowing the suite
            node = ET.fromstring(self.rfile.read(int(self.headers['Content-Length']))).find('{'+SOAP+'}Body')[0]
            urn, action = node.tag[1:].split('}')
            service = next(k for k, v in SERVICES.items() if v == urn)
            args = {child.tag: child.text or '' for child in node}
            assert self.path == PATHS[service] or (action == 'GetPositionInfo' and self.path == '/MediaRenderer/AVTransport/Control')
            assert self.headers['SOAPAction'] == '"'+urn+'#'+action+'"'
            with s.lock:
                now = time.monotonic()
                s.requests.append((action, args, service, now))
                silent = self.missing(action, now)
                if silent:
                    s.silence_misses.append((action, now))
                    s.busy -= 1
                else:
                    if getattr(s, 'all_soap_delay', 0): time.sleep(s.all_soap_delay)
                    elif action in ('Browse', 'GetZoneGroupState') and s.soap_delay: time.sleep(s.soap_delay)
                    before = getattr(s, 'before_action', lambda *_: None)(action, args)
                    if before is not None:
                        result, fault = before
                    elif s.read_fault_once and s.read_fault_once[0] == action:
                        result, fault = {}, s.read_fault_once[1]
                        s.read_fault_once = None
                    else:
                        result, fault = self.action(service, action, args)
                    silent = getattr(s, 'drop_reply', lambda *_: False)(action, args)
                    if action == 'Seek' and s.soap_delay and not getattr(s, 'fullq_audio', False):
                        s.read_audio(sum(int(v)*w for v,w in zip(args['Target'].split(':'),(3600,60,1))) if args.get('Unit') == 'REL_TIME' else None)
                    s.busy -= 1
            if silent:
                self.withhold_answer()
                return
            if not fault and s.echo_edits and (action in ('AddURIToQueue', 'AddMultipleURIsToQueue', 'RemoveTrackRangeFromQueue') or
                    action in ('SetAVTransportURI', 'Play', 'Seek') and s.uri.startswith('x-rincon-queue:')):
                with s.lock:
                    fields = dict(NumberOfTracks=str(len(s.items)), CurrentTrack=s.position['Track'],
                                  CurrentTrackURI=s.position['TrackURI'], RelativeTimePosition=s.position['RelTime'],
                                  AVTransportURI=s.uri, TransportState=s.transport_state)
                    if action != 'Play':s.edit_events.append((action, dict(fields)))
                s.echo_queue.put(fields)
            if fault:
                self.send(f'<s:Envelope xmlns:s="{SOAP}"><s:Body><s:Fault><detail><UPnPError>'
                          f'<errorCode>{fault}</errorCode><errorDescription>fixture rejection</errorDescription>'
                          '</UPnPError></detail></s:Fault></s:Body></s:Envelope>', 500)
            else:
                values = ''.join('<'+k+'>'+escape(str(v))+'</'+k+'>' for k, v in result.items())
                self.send(f'<s:Envelope xmlns:s="{SOAP}"><s:Body><u:{action}Response xmlns:u="{urn}">'
                          f'{values}</u:{action}Response></s:Body></s:Envelope>')
                if getattr(s, 'fullq_audio', False) and action in ('Seek', 'Play') and s.transport_state == 'PLAYING':
                    s.read_audio(action_at=now)
        except (ET.ParseError, UnicodeError):
            with s.lock:
                s.busy = max(0, s.busy-1)
            self.send(f'<s:Envelope xmlns:s="{SOAP}"><s:Body><s:Fault><detail><UPnPError>'
                      '<errorCode>402</errorCode><errorDescription>Invalid Args</errorDescription>'
                      '</UPnPError></detail></s:Fault></s:Body></s:Envelope>', 500)
        except Exception as error:
            with s.lock:
                s.errors.append(repr(error)); s.busy = max(0, s.busy-1)
            self.send('', 500)

    def action(self, service, action, a):
        s = self.server
        writes = {'SetAVTransportURI','AddURIToQueue','AddMultipleURIsToQueue','Play','Pause','Stop','Seek',
                  'RemoveTrackRangeFromQueue','SetCrossfadeMode','SetPlayMode','SaveQueue','DestroyObject',
                  'ReorderTracksInSavedQueue'}
        if getattr(s, 'reject_writes', False) and action in writes: return {}, '712'
        if action == 'SetCrossfadeMode' and a['CrossfadeMode'] == '1' and getattr(s, 'restore_fault', ''):
            return {}, s.restore_fault
        if action == 'Stop' and getattr(s, 'stop_fault', ''): return {}, s.stop_fault
        if action == 'GetZoneGroupState':
            other = ('<ZoneGroupMember UUID="RINCON_OTHER" ZoneName="Other" Location="http://127.0.0.1:'+str(s.server_port)+'/description.xml"/>') if s.grouped else ''
            if s.grouped and int(s.grouped)>1:
                other += '<ZoneGroupMember UUID="RINCON_SECOND" ZoneName="Second" Location="http://127.0.0.1:'+str(s.server_port)+'/description.xml"/>'
            topology = ('<ZoneGroupState><ZoneGroups><ZoneGroup Coordinator="'+getattr(s,'coordinator_uuid','RINCON_TEST')+'" ID="test">'
                        '<ZoneGroupMember UUID="RINCON_TEST" ZoneName='+quoteattr(getattr(s, 'room_name', 'Study'))+' Location="http://127.0.0.1:'+str(s.server_port)+
                        '/description.xml"/>'+other+'</ZoneGroup></ZoneGroups></ZoneGroupState>')
            return {'ZoneGroupState': topology}, None
        if action == 'Browse':
            if service == 'Queue':
                assert a['QueueID'] == '0'
                if s.race_page and int(a['StartingIndex']):
                    s.race_page = False; s.update += 1
                entries, revision, saved = s.items, s.update, False
            else:
                assert service == 'ContentDirectory'
                if a['ObjectID'] == 'SQ:':
                    assert a['BrowseFlag'] == 'BrowseDirectChildren'
                    entries = [p for p in s.saved if not (s.hide_save and p['id'] == s.last_save)]
                    revision, saved = s.saved_update, True
                    if any(p['id'] == s.last_save for p in entries): s.verified_save = True
                else:
                    item = next((p for p in s.saved if p['id'] == a['ObjectID']), None)
                    if item is None: return {}, '701'
                    saved = a['BrowseFlag'] == 'BrowseMetadata'
                    assert saved or a['BrowseFlag'] == 'BrowseDirectChildren'
                    entries = [item] if saved else s.snapshots[item['id']]
                    revision = item.get('update', 0)
            start, count = int(a['StartingIndex']), int(a['RequestedCount'])
            page = entries[start:start+count]
            return dict(Result=didl(page, saved), NumberReturned=len(page), TotalMatches=len(entries), UpdateID=revision), None
        assert service == 'AVTransport' or action == 'DestroyObject'
        if action == 'SaveQueue':
            if s.fail_save: return {}, '701'
            assert a['Title'].startswith('Before YeneY ') and not a['ObjectID']
            item = dict(id='SQ:'+str(s.next_id), title=a['Title'], date='2026-10-19T12:34:00Z')
            s.next_id += 1; s.saved.append(item); s.saved_update += 1
            s.last_save, s.verified_save = item['id'], False
            s.snapshots[item['id']] = copy.deepcopy(s.items)
            return {'AssignedObjectID': item['id']}, None
        if action == 'ReorderTracksInSavedQueue':
            item = next(p for p in s.saved if p['id'] == a['ObjectID'])
            update = item.get('update', 0)
            if int(a['UpdateID']) != update: return {}, '1028'
            rows = s.snapshots[item['id']]
            indices = list(map(int, a['TrackList'].split(',')))
            assert a['NewPositionList'].split(',') == [''] * len(indices)
            assert len(set(indices)) == len(indices) and all(0 <= i < len(rows) for i in indices)
            for index in sorted(indices, reverse=True):
                del rows[index]
            item['update'] = update + 1
            return {'NewUpdateID': update + 1}, None
        if action == 'DestroyObject':
            item = next(p for p in s.saved if p['id'] == a['ObjectID'])
            assert not s.snapshots[item['id']]
            s.saved.remove(item); s.saved_update += 1
            del s.snapshots[item['id']]
            return {}, None
        if action == 'GetMediaInfo': return {'CurrentURI': s.uri, 'NrTracks': str(getattr(s, 'media_count', len(s.items)))}, None
        # AVTransport settings belong to the coordinator's active queue.
        if action == 'SetPlayMode':
            assert a['InstanceID'] == '0'
            if getattr(s, 'coordinator_uuid', 'RINCON_TEST') != 'RINCON_TEST' or not s.uri.startswith('x-rincon-queue:'):
                return {}, '712'
            if a['NewPlayMode'] not in ('NORMAL', 'REPEAT_ALL', 'REPEAT_ONE',
                                        'SHUFFLE', 'SHUFFLE_NOREPEAT', 'SHUFFLE_REPEAT_ONE'):
                return {}, '402'
            s.play_mode = a['NewPlayMode']
            return {}, None
        if action == 'GetTransportSettings': return {'PlayMode': s.play_mode}, None
        if action == 'GetPositionInfo':
            reltime = 'NOT_IMPLEMENTED' if getattr(s, 'position_variant', '') == 'not-implemented' else s.position['RelTime']
            return dict(s.position, RelTime=reltime), None
        if action == 'GetTransportInfo': return {'CurrentTransportState': s.transport_state}, None
        if action == 'GetCrossfadeMode': return {'CrossfadeMode': int(s.crossfade)}, None
        if action == 'SetCrossfadeMode':
            if getattr(s, 'crossfade_race', False):
                race=s.crossfade_race
                s.crossfade_race=False
                if race != 'own': s.uri='x-sonos-vli:spotify-raced-admission'
                return {}, '712'
            if s.uri.startswith('x-sonos-vli:'): return {}, '712'
            if getattr(s, 'crossfade_fault', None): return {}, s.crossfade_fault
            assert not getattr(s, 'require_backup', False) or s.verified_save
            if not s.ignore_crossfade: s.crossfade = a['CrossfadeMode'] == '1'
            return {}, None
        if action == 'RemoveTrackRangeFromQueue':
            if int(a['UpdateID']) != s.update: return {}, '803'
            assert not getattr(s, 'require_backup', False) or s.verified_save
            first, count = int(a['StartingIndex'])-1, int(a['NumberOfTracks'])
            del s.items[first:first+count]; s.update += 1
            s.renumber_current()
            return {'NewUpdateID': s.update}, None
        if action == 'AddMultipleURIsToQueue':
            if getattr(s, 'reject_batches', False): return {}, '402'
            if int(a['UpdateID']) != s.update: return {}, '803'
            uris = a['EnqueuedURIs'].split(' ')
            metadata = re.findall(r'<DIDL-Lite\b.*?</DIDL-Lite>', a['EnqueuedURIsMetaData'], re.S)
            assert len(uris) == len(metadata) == int(a['NumberOfURIs']) and 1 <= len(uris) <= 16
            before = int(a['DesiredFirstTrackNumberEnqueued'])
            first = before if before else len(s.items)+1
            for offset, (uri, document) in enumerate(zip(uris, metadata)):
                result, fault = self.action(service, 'AddURIToQueue', dict(InstanceID='0', EnqueuedURI=uri,
                    EnqueuedURIMetaData=document, DesiredFirstTrackNumberEnqueued=str(first+offset), EnqueueAsNext='0'))
                assert not fault
            return dict(NumTracksAdded=len(uris), FirstTrackNumberEnqueued=first,
                        NewQueueLength=len(s.items), NewUpdateID=s.update), None
        if action == 'AddURIToQueue':
            assert set(a) == {'InstanceID', 'EnqueuedURI', 'EnqueuedURIMetaData',
                              'DesiredFirstTrackNumberEnqueued', 'EnqueueAsNext'}
            if getattr(s, 'fail_add', False): return {}, '402'
            if s.race_add:
                s.race_add = False; s.add_foreign()
            assert not s.crossfade and a['InstanceID'] == '0'
            assert a['EnqueueAsNext'] == '0'
            before=int(a['DesiredFirstTrackNumberEnqueued'])
            assert 0 <= before <= len(s.items)+1
            uri = a['EnqueuedURI']; u = urlsplit(uri)
            assert u.hostname == '127.0.0.1'
            assert (getattr(s, 'legacy_queue_urls', False) and u.path == '/music/queue.wav') or u.path.startswith('/yeney/q/') and u.path.endswith(('.wav', '.flac')) and not u.query and not u.path.startswith('/music/')
            metadata = ET.fromstring(a['EnqueuedURIMetaData'])
            assert metadata.tag == '{urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/}DIDL-Lite'
            assert len(metadata) == 1 and metadata[0].tag.rsplit('}', 1)[-1] == 'item'
            item = metadata[0]
            s.item_ids[uri] = item.attrib['id']
            # All queue submissions, including remote-finite continuations, need
            # these elements even when disabled/unknown (Sonos discards otherwise).
            expected = ['{http://purl.org/dc/elements/1.1/}title',
                        '{http://purl.org/dc/elements/1.1/}creator',
                        '{urn:schemas-upnp-org:metadata-1-0/upnp/}artist',
                        '{urn:schemas-upnp-org:metadata-1-0/upnp/}album']
            assert [node.tag for node in item][:4] == expected, a['EnqueuedURIMetaData']
            assert len([n for n in item if n.tag.rsplit('}', 1)[-1] == 'res']) == 1
            fields = {n.tag.rsplit('}', 1)[-1]: n.text for n in item}
            resource = next(n for n in item if n.tag.rsplit('}', 1)[-1] == 'res')
            assert fields['class'] == 'object.item.audioItem.musicTrack'
            assert fields['title'].startswith(getattr(s, 'expected_title_prefix', 'Title & '))
            assert fields.get('album') in getattr(s, 'expected_albums', ['Album & fixture'])
            form = 'flac' if u.path.endswith('.flac') else 'wav'
            assert resource.text == uri and resource.attrib['protocolInfo'] == f'http-get:*:audio/{form}:*'
            assert resource.attrib['bitsPerSample'] in (('16', '24') if form == 'flac' else ('24',))
            assert resource.attrib['nrAudioChannels'] == '2'
            insertion=before-1 if before else len(s.items)
            s.items.insert(insertion,dict(uri=uri, metadata=fields, resource=resource.attrib)); s.update += 1
            s.renumber_current()
            return dict(NumTracksAdded=1, FirstTrackNumberEnqueued=insertion+1, NewQueueLength=len(s.items), NewUpdateID=s.update), None
        if action == 'SetAVTransportURI':
            if a.get('CurrentURIMetaData'):
                ET.fromstring(a['CurrentURIMetaData']) # strict XML 1.0, including nested DIDL
            assert a['CurrentURI'] == 'x-rincon-queue:RINCON_TEST#0'
            s.uri = a['CurrentURI']; s.renumber_current(); return {}, None
        if action in ('Next', 'Previous'):
            target = int(s.position['Track']) + (1 if action == 'Next' else -1)
            return self.action(service, 'Seek', dict(Unit='TRACK_NR', Target=str(target)))
        if action == 'Seek':
            if a['Unit'] == 'TRACK_NR':
                track = int(a['Target'])
                assert 1 <= track <= len(s.items)
                s.position = dict(Track=str(track), TrackURI=s.items[track-1]['uri'], RelTime='00:00:00')
            else:
                assert a['Unit'] == 'REL_TIME'
                s.position['RelTime'] = ':'.join(f'{int(v):02}' for v in a['Target'].split(':'))
            return {}, None
        if action in ('Pause', 'Stop'):
            s.transport_state = 'PAUSED_PLAYBACK' if action == 'Pause' else 'STOPPED'
            return {}, None
        if action == 'Play':
            assert s.uri == 'x-rincon-queue:RINCON_TEST#0' and not s.crossfade
            s.playing = True
            if getattr(s, 'follow_controls', False):
                s.transport_state = 'PLAYING'
            return {}, None
        raise AssertionError((service, action, a))


def request(uri, method='GET', byte_range=None):
    u = urlsplit(uri); assert u.hostname == '127.0.0.1'
    connection = http.client.HTTPConnection(u.hostname, u.port, timeout=3)
    connection.request(method, u.path+('?' + u.query if u.query else ''), headers={} if byte_range is None else {'Range': byte_range})
    response = connection.getresponse()
    return connection, response

def serialized_audio(method):
    def call(self,*args,**kwargs):
        with self.audio_lock:return method(self,*args,**kwargs)
    return call

class FiniteDeviceAudio:
    """Opt-in device model: immutable WAV length, prefetch, disconnect and Range.

    The control-only fixtures retain their explicit position controls. Audio
    acceptance attaches this model and calls tick from GetPositionInfo.
    """
    def __init__(self, server, speed=1, progressive=False, prefetch=True):
        self.audio_lock=threading.RLock();self.active=False
        self.prefetch_enabled = prefetch
        self.progressive=progressive;self.real_eof=False
        self.server=server;self.speed=speed;self.cache={};self.requests=[]
        self.audio=bytearray();self.current=None;self.frame=0;self.stamp=time.monotonic()
        self.paused=False;self.connection=None;self.prefetch=[]
        self.closed=threading.Event()
        def play_audio():
            try:
                while not self.closed.wait(.02) and not server.closing:
                    self.tick()
            except Exception as error:
                server.errors.append('audio reader: '+repr(error))
                print('DEVICE AUDIO ERROR '+repr(error),flush=True)
        self.reader=threading.Thread(target=play_audio,daemon=True);self.reader.start()
    def start(self):
        with self.audio_lock:self.stamp=time.monotonic();self.active=True
    def close(self):
        self.closed.set();self.reader.join(5)
        assert not self.reader.is_alive(),'device audio reader did not stop'
        if self.connection:self.response.close();self.connection.close();self.connection=None
    def fetch(self, item):
        uri = item['uri']
        client, response = request(uri)
        try:
            assert response.status == 200
            reader = RowReader(response)
            response_length = int(response.getheader('Content-Length'))
            assert response_length == reader.header.wire_length
            try:
                pcm = reader.read_pcm()
            except http.client.IncompleteRead as error:
                if reader.header.flac:
                    raise
                pcm = error.partial
            self.requests.append(('GET', uri, 0, response.status))
            return reader.header, pcm
        finally:
            response.close()
            client.close()

    def open_current(self, offset, first=0, resync=False):
        if self.connection:
            self.response.close()
            self.connection.close()
        uri = self.current['uri']
        self.connection, self.response = request(uri, byte_range=f'bytes={offset}-' if offset else None)
        assert self.response.status == (206 if offset else 200)
        self.requests.append(('GET', uri, offset, self.response.status))
        previous = self.cache.get(uri)
        self.row = RowReader(self.response, previous[0] if offset and previous else None, first, resync)
        if not offset and previous:
            assert self.row.header == previous[0]
    def fixed_move(self, sample):
        # HIRES-01 Study and Port reopened the beginning, then asked on
        # a 4 KiB boundary shortly before the target (38 ms in Study 100).
        uri = self.current['uri']
        info = self.row.header
        assert info.flac and not info.packed_length
        self.response.close()
        self.connection.close()
        client, response = request(uri)
        try:
            response.read(85432)
            self.requests.append(('GET', uri, 0, 'probe-closed'))
        finally:
            response.close()
            client.close()
        position, _ = info.frame_range(max(0, sample - info.rate * 38 // 1000))
        offset = position // 4096 * 4096

        # The late traces bracket the outstanding request with two probes.
        def bracket():
            probes = []
            for adjacent in (offset - 16384, offset + 16384):
                if 0 < adjacent < info.wire_length:
                    client, response = request(uri, byte_range=f'bytes={adjacent}-')
                    self.requests.append(('GET', uri, adjacent, response.status))
                    probes.append((adjacent, client, response))
            for adjacent, client, response in probes:
                try:
                    self.probe_data[adjacent] = response.read(1024)
                finally:
                    response.close()
                    client.close()

        self.probe_data = {}
        retry = threading.Timer(.25, bracket)
        retry.start()
        try:
            self.open_current(offset, resync=bool(offset))
            # transitioning() ticks even under the reentrant audio lock.
            # Save the entire decoded block before that tick consumes its prefix.
            self.move_block = self.row.start, bytes(self.row.buffer)
            self.frame = self.row.start
        finally:
            retry.cancel()
            retry.join()
        return True

    def capture_restart(self, action, sample):
        if action == 'seek' and getattr(self.server, 'hires_moves', False):
            return self.fixed_move(sample)
        profile = getattr(self.server, 'flac_restart_capture', None)
        if not profile or not self.row.header.flac:
            return False
        from pathlib import Path
        import json
        patterns = json.loads((Path(__file__).parent / 'fixtures/flac-02-restart-pattern.json').read_text())
        info = self.row.header
        case = ('packed' if info.packed_length else 'fixed') + '-' + action
        captured = patterns[profile][case][0]
        uri = self.current['uri']
        if self.connection:
            self.response.close()
            self.connection.close()
            self.connection = None
        client, response = request(uri)
        try:
            assert response.status == 200
            assert len(response.read(min(info.wire_length, captured['probe_bytes']))) == min(
                info.wire_length, captured['probe_bytes'])
        finally:
            response.close()
            client.close()
        self.requests.append(('GET', uri, 0, 'probe-closed'))
        position, _ = info.frame_range(sample)
        offset = position // 16384 * 16384
        if offset >= info.wire_length:
            return True
        self.open_current(offset, resync=bool(offset))
        self.frame = self.row.start
        return True

    @serialized_audio
    def pause(self):
        self.tick();self.paused=True
        if self.connection:self.response.close();self.connection.close();self.connection=None
        self.server.transport_state='PAUSED_PLAYBACK'
    @serialized_audio
    def resume(self):
        if self.current and not self.capture_restart('pause', self.frame):
            c,r=request(self.current['uri']);r.read(16384);r.close();c.close()
            self.requests.append(('GET',self.current['uri'],0,'probe-closed'))
            offset, first = self.row.header.frame_range(self.frame)
            self.open_current(offset, first)
        self.paused=False;self.stamp=time.monotonic();self.server.transport_state='PLAYING'
    @serialized_audio
    def transitioning(self):
        self.tick();self.server.transport_state='TRANSITIONING'
        self.transition_until=time.monotonic()+.5
    def rebuffer(self):self.transitioning()
    @serialized_audio
    def seek(self,seconds):
        self.tick()
        info = self.row.header
        self.clock_frame = min(info.samples, int(seconds * info.rate))
        if not self.capture_restart('seek', self.clock_frame):
            offset, self.frame = info.frame_range(self.clock_frame, speaker_seek=True)
            if self.frame < info.samples:
                self.open_current(offset, self.frame)
        self.stamp = time.monotonic()
        self.transitioning()
    @serialized_audio
    def tick(self):
        if not self.active:return
        s=self.server;now=time.monotonic()
        if s.all_silent:return
        if s.transport_state=='TRANSITIONING' and now>=getattr(self,'transition_until',float('inf')):
            s.transport_state='PLAYING';self.stamp=now
        if s.transport_state!='PLAYING' or self.paused:
            self.stamp=now;return
        uri=s.position['TrackURI']
        item=next((i for i in s.items if i['uri']==uri),None)
        if not item or 'resource' not in item:return
        if self.current is not item:
            self.current = item
            self.frame = self.clock_frame = 0
            if not self.progressive and uri not in self.cache:
                self.cache[uri] = self.fetch(item)
            self.open_current(0)
            if self.progressive:
                self.cache[uri] = self.row.header, None
                self.real_eof = False
            self.stamp = time.monotonic()
            return
        info = self.row.header
        rate, declared = info.rate, info.samples
        reference = self.cache[uri][1]
        real = declared if self.progressive else len(reference) // 6
        limit = min(declared, real)
        advance = int((now - self.stamp) * rate * self.speed)
        target = min(limit, self.frame + advance)
        index = s.items.index(item)

        def consume(to):
            count = (to - self.frame) * 6
            received = self.row.read_pcm(count) if count else b''
            if self.progressive:
                assert len(received) % 6 == 0
                self.real_eof = len(received) < count
            else:
                assert received == reference[self.frame * 6:to * 6], 'device Range changed PCM'
            self.audio.extend(received)
            self.frame += len(received) // 6
            self.clock_frame += len(received) // 6
        threshold=max(0,declared-int(6.5*rate))
        if self.prefetch_enabled and index+1<len(s.items) and s.items[index+1]['uri'] not in self.cache and target>=threshold:
            consume(max(self.frame,threshold))
            following=s.items[index+1]
            self.prefetch.append((uri,(declared-self.frame)/rate))
            self.cache[following['uri']]=self.fetch(following)
        consume(target);self.stamp=now
        elapsed=self.clock_frame//rate
        s.position['RelTime']=f'{elapsed//3600:02}:{elapsed//60%60:02}:{elapsed%60:02}'
        if self.frame==limit or self.real_eof:
            if index+1<len(s.items):
                following=s.items[index+1]
                s.position=dict(Track=str(index+2),TrackURI=following['uri'],RelTime='00:00:00')
                self.current=None
            else:
                s.transport_state='STOPPED'
                if self.connection:self.response.close();self.connection.close();self.connection=None


class Controller:
    """Keep simulated phone writes separate from the bridge's SOAP history."""

    def __init__(self, speaker):
        self.speaker = speaker
        self.handler = object.__new__(Handler)
        self.handler.server = speaker
        self.calls = []

    # Decode the same transport vocabulary the gateway accepts.
    def send(self, line):
        action, _, value = line.partition(' ')
        if action == 'Play':
            return self.call(action, dict(Speed='1'))
        if action in ('SeekTrack', 'SeekTime'):
            unit = 'TRACK_NR' if action == 'SeekTrack' else 'REL_TIME'
            return self.call('Seek', dict(Unit=unit, Target=value))
        return self.call(action, dict(NewPlayMode=value) if value else {})

    def call(self, action, args):
        s = self.speaker
        with s.lock:
            if action != 'Browse':
                args = dict(InstanceID='0', **args)
            self.calls.append((time.monotonic(), action, args))
            result = self.apply(action, args)
        # Supposed event granularity where the capture only shows resulting state.
        if action in ('SetMute', 'SetVolume'):
            self.render_event(action[3:], args['Desired'+action[3:]])
        elif action == 'SetPlayMode':
            s.notify_transport(dict(CurrentPlayMode=s.play_mode))
        elif action == 'SetCrossfadeMode':
            s.notify_transport(dict(CurrentCrossfadeMode=int(s.crossfade)))
        elif not action.startswith('Get') and action != 'Browse':
            s.notify_transport()
        return result

    def apply(self, action, args):
        s = self.speaker
        if action == 'Browse':
            assert args['ObjectID'] == 'Q:0'
            return dict(Result=didl(s.items[:100]), NumberReturned=min(len(s.items), 100),
                        TotalMatches=len(s.items), UpdateID=s.update)
        if action in ('SetMute', 'SetVolume'):
            assert args['Channel'] == 'Master'
            mute = action == 'SetMute'
            value = int(args['Desired'+action[3:]])
            assert 0 <= value <= (1 if mute else 100)
            setattr(s, 'muted' if mute else 'volume', value)
            return {}
        if action in ('ReorderTracksInQueue', 'RemoveTrackRangeFromQueue', 'RemoveAllTracksFromQueue'):
            return self.edit(action, args)
        result, fault = self.handler.action('AVTransport', action, args)
        assert not fault, (action, fault)
        return result

    def edit(self, action, args):
        # Supposed one revision per edit. Keep the playing URI across renumbering.
        s = self.speaker
        if action == 'RemoveAllTracksFromQueue':
            s.items.clear()
            s.transport_state = 'STOPPED'
            s.playing = False
        else:
            assert args['NumberOfTracks'] == '1'
            start = int(args['StartingIndex'])-1
            if action == 'ReorderTracksInQueue':
                assert int(args['UpdateID']) == s.update
                before = int(args['InsertBefore'])-1
                s.items.insert(before-int(start < before), s.items.pop(start))
            else:
                assert args['UpdateID'] == '0'
                s.items.pop(start)
        s.update += 1
        s.renumber_current()
        return dict(NewUpdateID=s.update, NewQueueLength=len(s.items))

    def render_event(self, tag, value):
        # Supposed Master-channel LastChange, matching the subscription used by the binary.
        callback = getattr(self.speaker, 'volume_callback', '')
        if not callback:
            return
        u = urlsplit(callback)
        inner = f'<Event><InstanceID val="0"><{tag} channel="Master" val="{value}"/></InstanceID></Event>'
        body = ('<e:propertyset xmlns:e="urn:schemas-upnp-org:event-1-0"><e:property>'
                '<LastChange>'+escape(inner)+'</LastChange></e:property></e:propertyset>')
        c = http.client.HTTPConnection(u.netloc, timeout=3)
        try:
            c.request('NOTIFY', u.path, body, headers={'NT':'upnp:event', 'NTS':'upnp:propchange',
                      'SID':'uuid:binary', 'SEQ':str(len(self.calls))})
            reply = c.getresponse()
            reply.read()
            assert reply.status == 200
        finally:
            c.close()
