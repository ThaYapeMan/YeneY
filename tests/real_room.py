#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Run the guarded room checks. Raw evidence contains private library metadata."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import signal
import socket
import tarfile
import time
from urllib.parse import unquote
import xml.etree.ElementTree as ET
from zoneinfo import ZoneInfo

from sonos_app import App

ZONE = ZoneInfo('Europe/Amsterdam')
CACHE = Path('.test-cache/realroom-01')


def now():
    return datetime.now(ZONE)


def ms(start):
    return round((time.time() - start) * 1000)


def seconds(value):
    h, m, s = value.split(':')
    return int(h)*3600 + int(m)*60 + float(s)


def records(words):
    rows = []
    for word in words:
        key, _, value = word.partition(':')
        if key == 'id':
            rows.append({})
        if rows:
            rows[-1][key] = value
    return rows


class Denied(Exception):
    pass


class Limit(BaseException):
    pass


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def check_repeat_release(actions, original, restored):
    # Release stops playback before restoring the speaker's own play mode.
    # Only the live change belongs to the repeat-off leg.
    check('Stop' in actions, 'missing release Stop')
    stop = actions.index('Stop')
    check(actions[:stop].count('SetPlayMode') == 1, 'repeat off writes')
    check(actions[stop+1:].count('SetPlayMode') <= 1, 'repeat restore writes')
    check(restored == original, 'repeat restore mode')


def library_closed(config, clock):
    # A null interval explicitly keeps the disk available around the clock.
    hours = config.get('library_closed', {'start': 1, 'weekday_end': 9, 'weekend_end': 10})
    return hours is not None and hours['start'] <= clock.hour < hours[
        'weekend_end' if clock.weekday() >= 5 else 'weekday_end']


class Room:
    def __init__(self, config, name):
        self.config = config
        self.address = tuple(config['gateway'])
        self.name = name
        self.options = config['rooms'][name]
        self.player = self.options['player']
        self.app = App(self.speaker)
        self.folder = CACHE / now().strftime('%Y%m%d-%H%M%S-%f')
        self.folder.mkdir(parents=True, mode=0o700)
        self.results = []
        self.deadline = float('inf')
        self.denied = set()
        self.taken = False
        self.cleaning = False

    def save(self, file, data):
        with (self.folder/file).open('a') as out:
            print(json.dumps(data), file=out)

    def send(self, line, *, first=False):
        if time.monotonic() > self.deadline and not self.cleaning:
            raise Limit('Room time allowance exhausted')
        if line in self.denied:
            raise Denied()
        if '\n' in line or '\r' in line:
            raise ValueError('Invalid gateway command')
        with socket.create_connection(self.address, 5) as conn:
            timestamp = now().isoformat()
            self.save('commands', [timestamp, line.replace(self.player, 'player')])
            if first:
                self.taken = True
            conn.sendall((line+'\n').encode())
            with conn.makefile(encoding='utf8') as stream:
                head = stream.readline().strip()
                count = re.search(r'lines:(\d+)', head)
                body = [stream.readline() for _ in range(int(count[1]))] if count else []
        self.save('raw', [timestamp, head, body])
        if 'error:readonly-gateway-denied' in head:
            self.denied.add(line)
            if first:
                self.taken = False
            raise Denied()
        check(head and all(body), 'incomplete reply')
        return head, ''.join(body)

    def lms(self, cmd, library=False, first=False):
        head, _ = self.send(('' if library else self.player+' ')+cmd, first=first)
        return [unquote(w) for w in head.split()]

    def speaker(self, cmd):
        head, body = self.send(f'sonos {self.name} {cmd}')
        check(head.startswith('sonos status:200 '), cmd.split()[0]+' '+head.split()[1])
        return {e.tag.split('}')[-1]: e.text or '' for e in ET.fromstring(body).iter()}

    def logs(self, start):
        head, body = self.send(f'yeneylog {int(start)} {int(time.time())+1} {self.name}')
        check('truncated:0' in head, 'incomplete log')
        result = []
        for line in body.splitlines():
            match = re.search(r'\b(\d\d:\d\d:\d\d\.\d+)', line)
            if match:
                stamp = datetime.combine(now().date(), datetime.strptime(match[1], '%H:%M:%S.%f').time(), ZONE)
                if stamp.timestamp() >= start:
                    result.append((round((stamp.timestamp()-start)*1000), line))
        return result

    def state(self):
        data = {'clock': now().isoformat()}
        for key in ('status - 1', 'mode', 'power', 'playlist tracks', 'playlist index',
                    'mixer muting', 'mixer volume', 'playlist shuffle', 'playlist repeat'):
            reply = self.lms(key if key == 'status - 1' else key+' ?')
            if key == 'status - 1':
                data[key] = {k: v for k, v in (w.split(':', 1) for w in reply if ':' in w)
                             if k in ('mode', 'id', 'duration', 'time', 'playlist_cur_index', 'playlist_tracks')}
            else:
                data[key] = reply[-1]
        data['playmode'] = self.mode()
        data['mute'] = self.speaker('GetMute')['CurrentMute']
        # LMS can return a bare key for an unset mute preference. Preserve
        # the observed effective speaker mute in that case.
        if data['mixer muting'] == 'muting':
            data['unset mute'] = True
            data['mixer muting'] = data['mute']
        data['volume'] = self.speaker('GetVolume')['CurrentVolume']
        data['queue'] = self.speaker('Queue 0 1')['TotalMatches']
        self.save('state', data)
        print(data, flush=True)
        return data

    def mode(self):
        return self.speaker('GetTransportSettings')['PlayMode']

    def status(self, count=1):
        words = self.lms(f'status {"-" if count == 1 else 0} {count} tags:d')
        return dict(w.split(':', 1) for w in words if ':' in w), records(words)

    def sample(self):
        status, _ = self.status()
        state = self.speaker('GetTransportInfo')['CurrentTransportState']
        pos = self.speaker('GetPositionInfo')
        return (status['mode'], int(status.get('playlist_cur_index', -1)), state,
                int(pos['Track']), float(status.get('time', 0)),
                seconds(pos['RelTime']) if ':' in pos['RelTime'] else -1)

    def wait(self, test, timeout=7):
        until = time.monotonic()+timeout
        while True:
            sample = self.sample()
            if test(*sample):
                return sample
            check(time.monotonic() < until, f'timeout {sample}')
            time.sleep(.16)

    def playing(self, index=None):
        return self.wait(lambda m, i, s, r, *_: m == 'play' and s == 'PLAYING'
                         and i+1 == r and (index is None or i == index))

    def discover(self):
        albums = records(self.lms('albums 0 30', True))
        for album in albums:
            rows = records(self.lms('titles 0 21 album_id:'+album['id']+' tags:doTt', True))
            if (6 <= len(rows) <= 16 and all(float(t.get('duration', 0)) > 95 for t in rows)
                    and all(t['type'] == 'flc' and t['samplerate'] == '44100' for t in rows)):
                self.album = sorted(rows, key=lambda t: int(t.get('tracknum', 0)))
                break
        else:
            raise ValueError('No suitable album')
        # Select a long native file so a two-second drag outruns production.
        self.hires = None
        self.formats = {}
        offset = 0
        while True:
            words = self.lms(f'titles {offset} 1000 tags:doTIr', True)
            tracks = records(words)
            for track in tracks:
                kind = track.get('type', '')
                rate = int(track.get('samplerate', 0))
                if not rate or float(track.get('duration', 0)) < 30:
                    continue
                if kind == 'flc' and rate in (88200, 96000, 176400, 192000):
                    # Prefer the suite's chosen long track when one is configured.
                    preferred = self.config.get('hires_id')
                    if (self.hires is None or track['id'] == preferred or
                            (self.hires['id'] != preferred and
                             float(track['duration']) > float(self.hires['duration']))):
                        self.hires = track
                if kind == 'flc':
                    kind += str(rate)

                self.formats.setdefault(kind, track)
            offset += len(tracks)
            if not tracks or offset >= int(words[-1].split(':')[-1]):
                break
        self.save('selection', [self.album, self.formats])

    def release(self):
        self.lms('stop')
        self.lms('playlist clear')
        self.wait(lambda m, i, s, *_: m == 'stop' and s != 'PLAYING')
        time.sleep(1.5)

    def restore(self):
        self.cleaning = True
        errors = []

        def attempt(fn, *args):
            try:
                return fn(*args)
            except Exception as exc:
                errors.append(type(exc).__name__)

        attempt(self.lms, 'stop')
        attempt(self.lms, 'playlist clear')
        for key in ('playlist shuffle', 'playlist repeat'):
            attempt(self.lms, key+' '+self.before[key])
        attempt(self.wait, lambda m, i, s, *_: m == 'stop' and s != 'PLAYING')
        time.sleep(2)
        if attempt(self.mode) != self.before['playmode']:
            attempt(self.app.mode, self.before['playmode'])
        attempt(self.lms, 'mixer muting '+self.before['mixer muting'])
        time.sleep(1)
        after = attempt(self.state)
        for key in ('playlist shuffle', 'playlist repeat', 'playmode', 'mixer muting'):
            if not after or after[key] != self.before[key]:
                errors.append(key)
        if after and after['volume'] != self.before['volume']:
            print('Speaker volume changed. Volume writes are forbidden.', flush=True)
        if not after or after['mode'] != 'stop' or after['playlist tracks'] != '0':
            errors.append('release')
        return errors

    def load(self, tracks=None):
        clock = now()
        if library_closed(self.config, clock):
            raise Limit('Library unavailable')
        start = time.time()
        self.lms('playlistcontrol cmd:load track_id:'+','.join(t['id'] for t in tracks or self.album))
        self.playing(0)
        return ms(start)

    def mirror(self, shuffle=False):
        until = time.monotonic()+8
        while True:
            _, rows = self.status(50)
            queue = self.speaker('Queue 0 50')
            lengths = [seconds(e.attrib['duration']) for e in ET.fromstring(queue['Result']).iter()
                       if 'duration' in e.attrib]
            expected = [float(t['duration']) for t in rows]
            ids = [t['id'] for t in rows]
            original = [t['id'] for t in self.album]
            if (len(lengths) == len(original) == int(queue['TotalMatches']) == len(rows)
                    and sorted(ids) == sorted(original)
                    and (ids != original if shuffle else ids == original)):
                delta = max(abs(a-b) for a,b in zip(lengths, expected))
                if delta <= 1:
                    return f'{len(rows)} rows max delta {round(delta*1000)}ms'
                check(time.monotonic() < until, f'duration delta {delta:.3f}s')
            check(time.monotonic() < until, f'mirror LMS {len(rows)} queue {len(lengths)}')
            time.sleep(.35)

    def fresh(self, tracks=None, repeat=0):
        self.release()
        return self.load_fresh(tracks, repeat)

    def load_fresh(self, tracks, repeat):
        # Repeat checks need to read the unowned mode between release and load.
        self.lms('playlist shuffle 0')
        self.lms(f'playlist repeat {repeat}')
        delay = self.load(tracks)
        if tracks is None:
            self.mirror()
        return delay

    def move(self, action, target, app=False):
        start = time.time()
        if app:
            if isinstance(action, int):
                self.app.tap(action)
            else:
                self.app.press(action)
        else:
            self.lms('playlist index '+action)
        self.playing(target)
        follow = ms(start)
        time.sleep(1.3)
        log = self.logs(start)
        writes = [m[1] for _, line in log if (m := re.search(r'SOAP action=(\w+)', line))
                  and not m[1].startswith('Get') and m[1] != 'Browse']
        mutations = [int(m[1]) for _, line in log
                     if (m := re.search(r'LMS mutation reason=\S+ command=playlist index (\d+)', line))]
        nav = [delay for delay, line in log if 'window lms-nav ' in line and f'to_index={target} ' in line
               and 'edits=0' in line]
        self.notes.append(f'{action}→{target} {follow if app else nav}ms writes={writes} LMS={mutations}')
        check(any('yeney:' in line for _, line in log), 'no bridge journal')
        if app:
            check(not writes and mutations == [target], 'app echo or wrong LMS count')
        else:
            check(writes == ['Seek'] and len(nav) == 1, 'navigation count or edit')
        self.playing(target)

    def navigate(self, kind):
        self.fresh()
        if kind == 'next':
            for i in (1, 2, 3):
                self.move('+1', i)
        elif kind == 'jump':
            for i in (5, 1, 4):
                self.move(str(i), i)
        elif kind == 'buttons':
            self.move('next', 1, True)
            self.move('previous', 0, True)
        elif kind == 'tap':
            self.move(2, 1, True)
            self.move(len(self.album), len(self.album)-1, True)
        else:
            self.lms('playlist index 3')
            self.playing(3)
            time.sleep(1)
            for i in (2, 1, 0):
                self.move('previous' if kind == 'app' else '-1', i, kind == 'app')

    def pause(self, app=False, early=False):
        self.fresh(self.album[:1] if early else None)
        if not early:
            time.sleep(2)
        start = time.time()
        for button, mode, state in [('pause', 'pause', 'PAUSED_PLAYBACK'), ('play', 'play', 'PLAYING')]:
            sample = self.sample()
            if early and button == 'pause':
                check(sample[4] < 1 and sample[5] < 1, 'first second missed')
            stamp = time.time()
            if app:
                self.app.press(button)
            else:
                self.lms('pause '+('1' if button == 'pause' else '0'))
            self.wait(lambda m, i, s, r, *_: m == mode and s == state and i == 0 and r == 1)
            self.notes.append(f'{button} {ms(stamp)}ms at {round(sample[4]*1000)}ms')
            time.sleep(.8)
        if app:
            log = self.logs(start)
            check(any('LMS mutation reason=speaker-pause' in line for _, line in log) and not any(re.search('SOAP action=(?!Get|Browse)', line) for _, line in log),
                  'bridge write or missing log')

    def seek(self, app=False, fractional=False):
        self.fresh()
        for target in ([float(self.album[0]['duration'])-8.25] if fractional else [70, 12]):
            start = time.time()
            if app:
                self.app.drag(target)
            else:
                self.lms(f'time {target}')
            sample = self.wait(lambda m, i, s, r, a, b: i == 0 and r == 1 and m == 'play'
                               and s == 'PLAYING' and all(abs(v-target-ms(start)/1000) < 2 for v in (a,b)))
            delay = ms(start)
            time.sleep(.9)
            sample = self.playing(0)
            delta = round(1000*(sample[4]-sample[5]))
            exact = [int(m[1]) for _, line in self.logs(start)
                     if (m := re.search(r'Exact Position seek occurrence=\d+ start_ms=(\d+)', line))]
            self.notes.append(f'{target:g}s {delay}ms LMS−row {delta}ms plugin={exact}')
            check(abs(delta) <= 1500, 'clock difference')
            if not app:
                check(any(abs(v-target*1000) < 500 for v in exact), 'plugin target')

    def hires_move(self, finish=False):
        track = self.hires
        check(track is not None, 'no high-rate FLAC')
        duration = float(track['duration'])
        target = int(duration) - (6 if finish else 20)
        self.fresh([track, self.album[0]])
        time.sleep(2)
        start = time.time()
        self.app.drag(target)
        self.wait(lambda m, i, s, r, a, b: (m, i, s, r) == ('play', 0, 'PLAYING', 1)
                  and b >= target+1 and abs(a-b) <= 2, 5)
        self.notes.append(f"id {track['id']} length {duration:g}s target {target}s +1 in {ms(start)}ms")
        if finish:
            self.playing_after_move(start)
        else:
            # Close the range so the reader writes its final counters.
            self.release()
        # A completed stored seek cannot prove a second download.
        log = self.logs(start)
        check(any('queue second occurrence=' in line and re.search(r' blocks=[1-9]', line)
                  for _, line in log), 'no blocks served by a second reader')

    def hires_lms(self, finish=False):
        # The URI, elapsed time and duration must all describe the original row.
        track = self.hires
        check(track is not None, 'no high-rate FLAC')
        duration = float(track['duration'])
        target = int(duration) - (6 if finish else 20)
        self.fresh([track, self.album[0]])
        time.sleep(2)
        uri = self.speaker('GetPositionInfo')['TrackURI']
        start = time.time()
        self.lms(f'time {target}')
        sample = self.wait(lambda m, i, s, r, a, b: (m, i, s, r) == ('play', 0, 'PLAYING', 1)
                           and target+1 <= b <= target+ms(start)/1000+1 and abs(a-b) <= 1, 5)
        pos = self.speaker('GetPositionInfo')
        check(uri and uri == pos['TrackURI'], 'changed row')
        check(abs(seconds(pos['TrackDuration']) - duration) <= 1, 'changed length')
        self.notes.append(f"id {track['id']} length {duration:g}s target {target}s "
                          f"+1 in {ms(start)}ms LMS {sample[4]} speaker {sample[5]}")
        if finish:
            self.playing_after_move(start)

    def playing_after_move(self, start):
        while ms(start) < 11000:
            m, i, s, r, *_ = self.sample()
            check(s != 'STOPPED' and m != 'stop', 'track dropped')
            if (m, i, s, r) == ('play', 1, 'PLAYING', 2):
                self.notes.append(f'natural change at {ms(start)}ms')
                return
            time.sleep(.2)
        raise AssertionError('missing natural successor')

    def ending(self, repeat=None):
        self.fresh(repeat=repeat or 0)
        index = 0 if repeat in (None, 1) else len(self.album)-1
        if index:
            self.lms(f'playlist index {index}')
            self.playing(index)
            time.sleep(1)
        start = time.time()
        duration = float(self.album[index]['duration'])
        self.lms(f'time {int(duration-8)}')
        previous = None
        while ms(start) < 12500:
            m, i, s, r, a, b = self.sample()
            if previous != (m, i, s, r):
                self.notes.append(f'{ms(start)}ms {m}/{i} {s}/{r} {a:.1f}/{b:g}s')
                previous = m, i, s, r
            if repeat is None:
                check(s != 'STOPPED' and m != 'stop', 'stopped at change')
            time.sleep(.25)
        log = self.logs(start)
        ends = [line for _,line in log if 'queue end decision=' in line]
        mutations = [line for _,line in log if 'LMS mutation reason=' in line and 'command=playlist index ' in line]
        self.notes.append(f'final {m}/{i} {s}/{r} {a:.1f}/{b:g}s ends={len(ends)} index writes={len(mutations)}')
        if repeat is None:
            check((m,i,s,r) == ('play',1,'PLAYING',2), 'natural change')
            # The seek itself starts a new stream. Count the following natural
            # start separately, rejecting any extra CLI selection.
            starts = [delay for delay, line in log if 'core: STMs ' in line]
            natural = [delay for delay, line in log if 'window lms-nav ' in line and 'kind=natural' in line]
            self.notes.append(f'STMs at {starts}ms natural={natural}')
            check(len(starts) == 2 and len(natural) == 1 and not mutations,
                  'expected seek start and one natural start')
        elif repeat == 0:
            self.notes.append(f'restart {self.fresh()}ms')
            check(len(ends) == 1 and m == 'stop', 'end decision or LMS stop')

    def repeat_edge(self, index, mode, change=None, original=None):
        # Exclude the setup seek from the natural boundary's command count.
        if index and self.sample()[1] != index:
            self.lms(f'playlist index {index}')
            self.playing(index)
        time.sleep(1)
        self.lms(f"time {int(float(self.album[index]['duration'])-8)}")
        self.wait(lambda m,i,s,r,a,b: i == index and s == 'PLAYING' and b > 60 and abs(a-b) < 2)
        time.sleep(1)
        start = time.time()
        if change is not None:
            self.lms(f'playlist repeat {change}')
            mode = change
        samples = []
        while ms(start) < 10000:
            samples.append(self.sample())
            time.sleep(.2)
        log = self.logs(start)
        actions = [m[1] for _, l in log if (m := re.search(r'SOAP action=(\w+)', l))
                   and not m[1].startswith('Get') and m[1] != 'Browse']
        starts = sum('core: STMs ' in l for _,l in log)
        m,i,s,r,a,b = samples[-1]
        states = sorted({x[2] for x in samples})
        self.notes.append(f'{states} {m}/{i} row {r} {a:.2f}/{b:g}s starts={starts} writes={actions}')
        if mode:
            # Repeat all advances from an interior row before wrapping.
            target = index if mode == 1 else (index + 1) % len(self.album)
            check(states == ['PLAYING'] and (m,i,r) == ('play',target,target+1), 'repeat row or transport')
            check(0 <= a < 6 and 0 <= b < 6 and abs(a-b) < 1.5, 'repeat clock')
            check(starts == 1, 'repeat start count')
        else:
            check((m,s) == ('stop','STOPPED') and starts == 0, 'repeat off')
        if not mode and change is not None:
            check_repeat_release(actions, original, self.mode())
        if mode:
            check(actions == ([] if change is None else ['SetPlayMode']), 'repeat writes')

    def repeat_case(self, case):
        # Cover acquisition, live changes and a subsequent ordinary end.
        last = len(self.album)-1
        if case == 'take':
            self.release()
            self.app.mode('SHUFFLE_NOREPEAT')
            self.lms('playlist shuffle 0')
            self.lms('playlist repeat 1')
            start = time.time()
            self.load()
            self.mirror()
            mode = self.mode()
            count = sum('SOAP action=SetPlayMode ' in l for _,l in self.logs(start))
            self.release()
            restored = self.mode()
            self.notes.append(f'take {mode} writes={count} restored {restored}')
            self.app.mode(self.before['playmode'])
            check((mode,count,restored) == ('REPEAT_ONE',1,'SHUFFLE_NOREPEAT'), 'takeover mode')
            return
        if case == 'change':
            # Capture the mode this acquisition must restore at the ordinary end.
            self.release()
            original = self.mode()
            self.load_fresh(None, 0)
            self.repeat_edge(last, 0, 1)
            self.repeat_edge(last, 1, 0, original)
            # Prepare a normal successor first. Then move under repeat one
            # and change to all while the duplicate is ready.
            self.fresh()
            self.lms('playlist repeat 1')
            self.wait_mode('REPEAT_ONE')
            self.repeat_edge(0, 1, 2)
            return
        self.fresh(repeat=1 if case == 'one' else 2)
        if case == 'off':
            self.wait_mode('REPEAT_ALL')
            self.lms('playlist repeat 0')
            self.wait_mode('NORMAL')
            self.repeat_edge(last, 0)
        else:
            self.repeat_edge(0 if case == 'one' else last, 1 if case == 'one' else 2)

    def wait_mode(self, expected):
        # The bridge reads LMS policy on its regular playlist poll.
        end = time.time()+3
        while self.mode() != expected:
            check(time.time() < end, f'missing {expected}')
            time.sleep(.2)

    def shuffle(self):
        self.fresh()
        self.lms('playlist shuffle 1')
        check(self.lms('playlist shuffle ?')[-1] == '1', 'shuffle not enabled')
        start = time.time()
        mismatch = None
        try:
            self.notes.append(self.mirror(True))
        except AssertionError as error:
            mismatch = str(error)
            self.notes.append(mismatch)
        self.notes.append(f'before Next {ms(start)}ms')
        self.playing()
        self.lms('playlist index +1')
        self.playing(1)
        self.notes.append('after Next '+self.mirror(True))
        check(not mismatch, 'stale before Next')

    def ownership(self):
        self.release()
        self.lms('playlist shuffle 0')
        self.lms('playlist repeat 0')
        self.app.mode('REPEAT_ALL')
        time.sleep(.5)
        old = self.mode()
        delay = self.load()
        during = self.mode()
        self.release()
        after = self.mode()
        self.notes.append(f'{old} → {during} → {after} {delay}ms')
        self.app.mode(self.before['playmode'])
        check((old, during, after) == ('REPEAT_ALL', 'NORMAL', 'REPEAT_ALL'), 'mode lifecycle')

    def buttons(self):
        self.fresh()
        for mode in ('REPEAT_ALL', 'SHUFFLE_NOREPEAT', 'NORMAL'):
            self.app.mode(mode)
            time.sleep(1)
            status, _ = self.status()
            self.notes.append(f"{mode}→{self.mode()} LMS repeat/shuffle "
                              f"{status['playlist repeat']}/{status['playlist shuffle']}")

    def format(self, kind):
        track = self.formats[kind]
        start = time.time()
        delay = self.fresh([track])
        time.sleep(.8)
        self.lms('stop')
        time.sleep(.6)
        forms = [m[1] for _, line in self.logs(start) if (m := re.search(r'row form .*?pack=(\w+)', line))]
        if not forms and any('form=wav' in line for _,line in self.logs(start)):
            forms.append('wav')
        self.notes.append(f"id {track['id']} {track['duration']}s {delay}ms {forms}")
        check(forms, 'row form missing')

    def radio(self, service, back=False):
        self.release()
        rows = records(self.lms(service+' items 0 30'))
        item = next((t for t in rows if t.get('type') == 'audio'), None)
        if not item:
            self.notes.append('no audio entry')
            return 'observed only'
        start = time.time()
        self.lms(service+' playlist play item_id:'+item['id'])
        self.wait(lambda m,i,s,*_: m == 'play' and s == 'PLAYING', 25)
        uri = self.speaker('GetMediaInfo')['CurrentURI']
        scheme = uri.partition(':')[0]
        self.notes.append(f'{ms(start)}ms source={scheme}')
        time.sleep(.5)
        check(any('mode=stream' in line or 'serving current generation' in line
                  for _, line in self.logs(start)), 'no stream evidence')
        check(scheme in ('http','https','x-rincon-mp3radio'), 'stream source')
        if back:
            self.notes.append(f'album {self.load()}ms')
            self.notes.append(self.mirror())
            check(self.speaker('GetMediaInfo')['CurrentURI'].startswith('x-rincon-queue:'), 'queue source')
        self.release()

    def start_album(self):
        self.notes.append(f'{self.fresh()}ms')
        self.notes.append(self.mirror())

    def restart(self):
        self.fresh()
        self.app.drag(15)
        self.wait(lambda m,i,s,r,a,b: min(a,b) >= 14)
        time.sleep(1)
        start = time.time()
        self.app.drag(0)
        self.wait(lambda m,i,s,r,a,b: i == 0 and r == 1 and s == 'PLAYING' and 0 <= min(a,b) and max(a,b) < 3)
        self.notes.append(f'restart {ms(start)}ms')

    def prepared(self):
        self.fresh()
        start = time.time()
        self.lms('time '+str(int(float(self.album[0]['duration'])-8)))
        self.wait(lambda m,i,s,r,a,b: b > float(self.album[0]['duration'])-10)
        time.sleep(2)
        pressed = time.time()
        self.app.press('next')
        self.playing(1)
        self.notes.append(f'follow {ms(pressed)}ms')
        positions = []
        while ms(pressed) < 6000:
            m,i,s,r,a,b = self.sample()
            positions.append((round(a,2),b))
            time.sleep(.35)
        self.notes.append(f'positions {positions}')
        log = self.logs(start)
        check(any('gapless=1' in line and dt < round((pressed-start)*1000) for dt,line in log),
              'no prepared successor evidence')
        check(not any(b[1] < a[1] for a,b in zip(positions,positions[1:])), 'row clock restarted')
        check((i,r) == (1,2), 'prepared selection lost')

    def app_stop(self):
        self.fresh()
        start = time.time()
        self.app.press('stop')
        self.wait(lambda m,i,s,*_: m == 'stop' and s == 'STOPPED')
        self.notes.append(f'{ms(start)}ms')

    def clear(self):
        self.fresh()
        start = time.time()
        self.release()
        count = self.speaker('Queue 0 1')['TotalMatches']
        self.notes.append(f'{ms(start)}ms rows={count} mode={self.mode()}')
        check(self.lms('playlist tracks ?')[-1] == '0' and count == '0', 'queue remains')

    def late_previous(self):
        # Use the measured late range so a restart cannot be mistaken for navigation.
        self.fresh()
        self.wait(lambda m, i, s, r, a, b: b >= 9 and a >= 9, 14)
        start = time.time()
        self.app.press('previous')
        self.wait(lambda m, i, s, r, a, b: i == 0 and r == 1 and 0 <= a < 2 and 0 <= b < 2)
        self.playing(0)
        check(not any('command=playlist index ' in line for _, line in self.logs(start)), 'index change')

    def paused_drag(self):
        # Observe both the frozen LMS query and the actual report before Play.
        self.fresh()
        time.sleep(3)
        self.app.press('pause')
        self.wait(lambda m, i, s, *_: m == 'pause' and s == 'PAUSED_PLAYBACK')
        start = time.time()
        self.app.drag(12)
        sample = self.wait(lambda m, i, s, r, a, b: m == 'pause' and s == 'PAUSED_PLAYBACK' and b == 12)
        self.notes.append(f'paused LMS {sample[4]}s')
        time.sleep(1)
        check(any('STMt ' in line and 'elapsed_ms=12000' in line for _, line in self.logs(start)),
              'missing paused position')
        self.app.press('play')
        self.wait(lambda m, i, s, r, a, b: m == 'play' and s == 'PLAYING' and 12 <= a < 15 and 12 <= b < 15)

    def cases(self):
        yield '01 album', self.start_album
        yield '02 natural', self.ending
        yield '03 next', self.navigate, 'next'
        yield '03 jump', self.navigate, 'jump'
        yield '04 seek', self.seek
        yield '05 pause', self.pause
        yield '05 early', self.pause, False, True
        # Buttons exercises early Previous, rows exercises double-click.
        yield '27 late Previous', self.late_previous
        yield '28 paused drag', self.paused_drag
        yield '06 buttons', self.navigate, 'buttons'
        yield '06 pause', self.pause, True
        yield '07 rows', self.navigate, 'tap'
        yield '08 drag', self.seek, True
        yield '03/09 LMS back', self.navigate, 'lms'
        yield '09 app back', self.navigate, 'app'
        yield '10 end', self.ending, 0
        yield '11 shuffle', self.shuffle
        yield '12 ownership', self.ownership
        for case in ('one', 'all', 'off', 'change', 'take'):
            yield '13 '+case, self.repeat_case, case
        yield '14 modes', self.buttons
        for kind in sorted(self.formats):
            yield '15 '+kind, self.format, kind
        yield '16 radio', self.radio, 'favorites'
        yield '16 plugin', self.radio, 'nporadio'
        yield '17 return', self.radio, 'favorites', True
        yield '19 app stop', self.app_stop
        yield '20 fractional', self.seek, False, True
        yield '21 restart', self.restart
        yield '22 prepared', self.prepared
        yield '23 high-rate drag', self.hires_move
        yield '24 high-rate end', self.hires_move, True
        yield '25 high-rate LMS', self.hires_lms
        yield '26 high-rate LMS end', self.hires_lms, True
        yield '18 clear', self.clear

    def case(self, name, fn, *args):
        for attempt in range(1, 4):
            start = time.time()
            self.notes = []
            result = 'observed only' if name.startswith('14 ') else 'pass'
            try:
                result = fn(*args) or result
            except Denied:
                result = 'denied'
            except (AssertionError, OSError, ET.ParseError) as error:
                self.notes.append(str(error))
                result = 'fail'
            finally:
                self.lms('stop')
            time.sleep(.5)
            try:
                log = self.logs(start)
            except (AssertionError, OSError, Denied) as error:
                log = []
                result = 'denied' if isinstance(error, Denied) else 'fail'
                self.notes.append('missing journal')
            row = [name, attempt, result, ms(start), '; '.join(self.notes)]
            self.save('cases', [start, row, log])
            self.results.append(row)
            print(*row, flush=True)
            if result == 'denied' or (attempt == 1 and result != 'fail'):
                break

    def run(self, only=None):
        print(self.folder, flush=True)
        try:
            self.before = self.state()
            if self.before['mode'] != 'stop' and not self.options.get('interrupt'):
                raise SystemExit(75)
            self.discover()
            if only and set(only) - {case[0] for case in self.cases()}:
                raise ValueError('Unknown case selection')
            self.deadline = time.monotonic()+60*self.options['minutes']-30
            try:
                self.lms('stop', first=True)
            except Denied:
                raise SystemExit(75)
            time.sleep(1)
            mute = self.speaker('GetMute')['CurrentMute']
            volume = self.speaker('GetVolume')['CurrentVolume']
            print('first mute', mute, 'volume', volume, flush=True)
            self.save('mute', [mute, volume])
            check(self.lms('mixer muting ?')[-1] == '1', 'LMS mute missing')
            for case in self.cases():
                if not only or case[0] in only:
                    self.case(*case)
        finally:
            for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
                signal.signal(sig, signal.SIG_IGN)
            if self.taken:
                errors = self.restore()
                if errors:
                    self.results.append(['restore', 1, 'fail', 0, str(errors)])
            table = ['case | attempt | result | elapsed ms | observations', '---|---|---|---|---']
            table += [' | '.join(map(str, row)) for row in self.results]
            (self.folder/'table.md').write_text('\n'.join(table)+'\n')
            with tarfile.open(self.folder.with_suffix('.tar.gz'), 'x:gz') as archive:
                archive.add(self.folder, arcname='evidence')
            print('\n'.join(table), self.folder.with_suffix('.tar.gz'), sep='\n')
        return int(any(row[2] in ('fail','denied') for row in self.results))


def interrupt(*_):
    raise KeyboardInterrupt


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--room', required=True)
    parser.add_argument('--only', action='append')
    options = parser.parse_args()
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, interrupt)
    raise SystemExit(Room(json.loads(options.config.read_text()), options.room).run(options.only))
