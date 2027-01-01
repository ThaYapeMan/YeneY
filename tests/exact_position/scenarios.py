# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Measure seek positions, fallback, compatibility and command lists."""
from collections import Counter
from itertools import groupby
import json
import os
import re
import shutil
from pathlib import Path
from statistics import median
import subprocess
import struct
import threading
import time
from urllib.parse import quote, unquote

from collision import Collision
from fixture import install_plugin, query_clock, wait_fast, with_fixture

CASE = os.environ.get('CASE', 'offsets')
STARTING = os.environ.get('STARTING') == '1'
PLUGIN_INSTALLED = CASE not in ('absent', 'restart', 'fallback-baseline')
LOG_MARKS = ('Exact Position ', 'window seek ', 'selection clock ', 'window replace ', 'relay fault=', 'worker fault=')


def parse(tokens):
    return dict(word.split(':', 1) for word in tokens[2:] if ':' in word)


def calls(sonos, start=0):
    return [(name, fields) for name, fields, *_ in sonos.requests[start:]
            if not name.startswith(('Get', 'Browse')) and name not in ('X_GetQueueVersion',)]


def diagnostic(text):
    return [line for line in text.splitlines() if any(mark in line for mark in LOG_MARKS)]


def clock_samples(c, count=120):
    values = []
    for _ in range(count):
        _, reported, renderer, _ = query_clock(c)
        values.append(reported - renderer)
        time.sleep(.025)
    return dict(median_ms=median(values), within_30_pct=100 * sum(abs(e) <= 30 for e in values) / len(values))



class StaleElapsed:
    def __init__(self):
        self.stale = 2200
        self.connected_seen = False
        self.finished = False
        self.pending = []
        self.lock = threading.Lock()

    def packet(self, record, packet, target):
        with self.lock:
            if not self.finished and record.get('event') == 'STMc' and not self.connected_seen:
                self.connected_seen = True
                packet = bytearray(packet)
                struct.pack_into('!I', packet, 8 + 37, self.stale // 1000)
                struct.pack_into('!I', packet, 8 + 43, self.stale)
            elif not self.finished and self.connected_seen and record['op'] == 'STAT':
                self.pending.append((target, packet))
                return
            target.sendall(packet)

    def release(self):
        with self.lock:
            self.finished = True
            for target, packet in self.pending:
                target.sendall(packet)
            self.pending.clear()


def fallback_commands(sonos, proxy, before, before_cli):
    commands = [unquote(entry['request']).split(' ', 1)[-1]
                for entry in proxy.records[before_cli:] if ' exactposition ' not in entry['request']]
    print('FALLBACK raw LMS commands:', commands, flush=True)
    return dict(speaker=[[name, fields] for name, fields in calls(sonos, before)],
                lms=without_repeat_reads(commands))


def without_repeat_reads(commands):
    # Polling can repeat the identical read while the local LMS settles.
    # Preserve the order and multiplicity of every mutation and discovery probe.
    return [entry for command, copies in groupby(commands)
            for entry in ([command] if command.startswith('status ') else copies)]


def discovery_trace(records):
    # Independent startup workers can finish in either order. Check Link separately.
    commands = [unquote(entry['request']).split(' ', 1)[-1] for entry in records]
    if not STARTING:
        assert commands.count('yeneylink ?') == 1, commands
        commands.remove('yeneylink ?')
    return commands


def run(c):
    cli, mac, sonos, proxy, rows, base = (
        c[key] for key in ('cli', 'mac', 'sonos', 'proxy', 'window_ids', 'base')
    )
    log = lambda: (base / 'bridge.log').read_text()
    expect = lambda key: wait_fast(lambda: key in log(), key)
    exact = lambda: parse(cli('exactposition ?', mac))
    seek_actions = lambda start: [fields for name, fields in calls(sonos, start) if name == 'Seek']
    plugin_fault = os.environ.get('PLUGIN_FAULT', '')
    fault_case = os.environ.get('QUERY_FAULT', 'none')
    if not STARTING:
        startup = ('absent' if not PLUGIN_INSTALLED else 'unsupported' if
                   plugin_fault.startswith('Slim::') else 'available')
        expect('Exact Position ' + startup)
    if probe := os.environ.get('WITHOUT_CONNECTED_REPORT'):
        # The standalone adapter exercise uses the real local CLI and its current player.
        subprocess.run([probe, mac], check=True)
    sonos.realtime = True

    def load():
        cli('playlistcontrol cmd:load track_id:' + ','.join(rows[:2]), mac)
        c['select_item'](0)
        expect('queue position source=websocket')
        wait_fast(lambda: sonos.position['TrackURI'] == c['items']()[0]['uri'], 'initial renderer row')
        return c['items']()[0]['uri']

    if CASE == 'restart':
        load()
        expect('queue row complete occurrence=1 ')
        cli('stop', mac)
        wait_fast(lambda: not c['items'](), 'release initial room before restarting LMS')
        def restart(plugin):
            c['stop'](c['lms'])
            directory = base / 'cache/InstalledPlugins/Plugins/ExactPosition'
            if plugin:
                install_plugin(base)
            elif directory.exists():
                shutil.rmtree(directory)
            c['lms'] = subprocess.Popen(c['command'], stdout=c['lms_log'], stderr=subprocess.STDOUT,
                                        start_new_session=True, env=c['perl_env'])
            def registered():
                try:
                    return cli('connected ?', mac)[-1] == '1'
                except OSError:
                    return False
            wait_fast(registered, 'player re-registered', 20)
        restart(True)
        expect('Exact Position available version=2')
        restart(False)
        wait_fast(lambda: log().count('Exact Position absent') == 2, 'plugin removal detected')
        query_rows = [entry for entry in proxy.records if ' exactposition ' in entry['request']]
        print('RESTART', json.dumps(query_rows), flush=True)
        assert len(query_rows) == 3 and c['bridge'].poll() is None, query_rows
        for line in diagnostic(log()):
            print(line)
        return

    collision = Collision() if CASE == 'collision' else None
    if collision:
        c['tap'].order = collision
    start_calls = len(sonos.requests)
    uri = load()
    expect('queue row complete occurrence=1 ')
    if CASE == 'absent':
        wait_fast(lambda: any(r.get('event') == 'STMe' for r in c['tap'].records), 'LMS stream open')
        time.sleep(.7)
        pre = len(sonos.requests)
        cli('time 12', mac)
        wait_fast(lambda: seek_actions(pre), 'in-row seek')
        def settled():
            fields = cli('status - 1', mac)
            return 'mode:play' in fields and 'waitingToPlay:1' not in fields
        wait_fast(settled, 'LMS reports the post-seek run playing')
        cli('pause 1', mac)
        wait_fast(lambda: sonos.transport_state == 'PAUSED_PLAYBACK', 'paused')
        wait_fast(lambda: cli('mode ?', mac)[-1] == 'pause', 'LMS reports paused')
        cli('pause 0', mac)
        wait_fast(lambda: sonos.transport_state == 'PLAYING', 'resumed')
        wait_fast(settled, 'LMS reports resumed')
        pre_change = len(sonos.requests)
        cli('playlist index 1', mac)
        wait_fast(lambda: any(name == 'Seek' for name, *_ in sonos.requests[pre_change:]), 'track change')
        time.sleep(.5)
        commands = discovery_trace(proxy.records)
        actual = dict(speaker=calls(sonos, start_calls), lms=commands)
        # Compare mutations in order, preserving arguments other than per-run identifiers.
        def normalize(trace):
            text = json.dumps(trace, sort_keys=True)
            text = re.sub(r'(/yeney/q/)[0-9a-f]{16}/', r'\1SESSION/', text)
            text = re.sub(r'(yeney:)[0-9a-f]{16}(?=-)', r'\1SESSION', text)
            return re.sub(r'(Before YeneY \(Study\) )\d{4}-\d\d-\d\d \d\d:\d\d', r'\1DATE', text)
        expected = json.loads(Path(__file__).with_name('without_plugin.json').read_text())
        if not STARTING:
            expected['lms'] = ['exactposition ?'] + [command + 'c' for command in expected['lms']]
            for name, fields in expected['speaker']:
                if name in ('AddURIToQueue', 'AddMultipleURIsToQueue'):
                    argument = 'EnqueuedURIMetaData' if name == 'AddURIToQueue' else 'EnqueuedURIsMetaData'
                    fields[argument] = re.sub(r'http://127.0.0.1:9000/music/\d+/cover.jpg',
                                              'http://127.0.0.1:1401/images/pulseaudio.png?id=2.13.2',
                                              fields[argument])
        print('T6 raw command lists:', normalize(actual), flush=True)
        actual['lms'] = without_repeat_reads(commands)
        assert normalize(actual) == normalize(expected), (normalize(expected), normalize(actual))
        probes = [entry for entry in proxy.records if ' exactposition ' in entry['request']]
        assert all(len(unquote(row['reply']).split()) <= 3 for row in probes), probes
        return

    if collision:
        wait_fast(collision.successor_ready.is_set, 'successor stream opened', timeout=10)
    if fault_case == 'baseline':
        wait_fast(lambda: sum(r.get('event') == 'STMe' for r in c['tap'].records) >= 2,
                  'LMS opened the successor without the plugin')
        ahead = {}
    elif plugin_fault.startswith('Slim::'):
        assert exact()['state'] == 'unsupported'
        ahead = {}
    else:
        ahead = wait_fast(lambda: (answer if answer.get('streaming_index') == '1' else None)
                      if (answer := exact()) else None, 'opened successor')
    print('AHEAD', json.dumps(ahead), flush=True)
    time.sleep(.2)
    if plugin_fault.startswith('version:'):
        assert 'lms_version=10.0.0 tested=0' in log(), diagnostic(log())

    counters = Counter()
    raw_ahead = (mac + ' exactposition ' + ' '.join(quote(f'{k}:{v}', safe='') for k, v in ahead.items()) + '\n').encode()
    fault_reasons = {
        'another-song': 'another-song', 'unopened': 'unopened', 'unsupported': 'unsupported',
        'no-reading': 'no-connected-reading', 'mismatch': 'different-connected-reading',
        'invalid-format': 'invalid-format', 'invalid-start': 'invalid-start', 'unanswered': 'no-answer', 'ahead': 'streamed-ahead',
    }
    hooked = False
    def intercept(wire):
        nonlocal hooked
        if b' exactposition ?' not in wire:
            return None
        counters['requests'] += 1
        if fault_case == 'ahead-once':
            if hooked:
                return None
            hooked = True
            return raw_ahead
        if fault_case == 'ahead':
            return raw_ahead
        if fault_case == 'unanswered':
            time.sleep(.35)
            return b''
        if fault_case == 'invalid-format':
            return wire
        reference = exact()
        base_fields = dict(version='2', plugin_version='0.3.1', lms_version='9.1.1', tested='1')
        if fault_case == 'unsupported':
            fields = dict(base_fields, state='unsupported', missing='playback_snapshot')
        else:
            fields = dict(base_fields, **{k: v for k, v in reference.items() if k not in base_fields})
            if fault_case == 'another-song':
                fields['index'] = '8'
            elif fault_case == 'unopened':
                fields['opened'] = '0'
                fields.pop('start_s', None)
            elif fault_case == 'no-reading':
                fields.pop('connected_jiffies_ms', None)
            elif fault_case == 'mismatch':
                fields['connected_jiffies_ms'] = str((int(fields.get('connected_jiffies_ms', '0')) + 1) % (1 << 32))
            elif fault_case == 'invalid-start':
                fields['start_s'] = 'invalid'
        return (mac + ' exactposition ' + ' '.join(quote(f'{k}:{v}', safe='') for k, v in fields.items()) + '\n').encode()

    dependency = base / 'cache/InstalledPlugins/Plugins/ExactPosition/query-fault'
    if fault_case == 'unsupported' and plugin_fault == 'runtime':
        dependency.write_text('Slim::Player::Client::streamStartTimestamp\n')
    elif fault_case not in ('none', 'baseline'):
        proxy.request_hook = intercept
    targets = os.environ.get('POSITIONS', '20,12.5,20.25').split(',')
    if CASE in ('relative-collision', 'end-collision'):
        stale = StaleElapsed()
        c['tap'].order = stale
        if CASE == 'relative-collision':
            assert targets == ['+12']
    if CASE == 'natural-scrub':
        wait_fast(lambda: float(cli('time ?', mac)[-1]) > 60,
                  'first track reaches its natural end', timeout=65)
        before_change = len(sonos.requests)
        c['select_item'](1)
        wait_fast(lambda: exact().get('index') == '1', 'LMS and renderer advanced naturally')
        uri = c['items']()[1]['uri']
        assert not seek_actions(before_change), 'test did not drive a natural transition'
        cli_mutations = [entry for entry in proxy.records if ' playlist index ' in entry['request']]
        assert not cli_mutations, cli_mutations
    for target in targets:
        before = len(sonos.requests)
        before_cli = len(proxy.records)
        offset = len(log())
        started = time.monotonic()
        cli('time ' + target, mac)
        wait_fast(lambda: seek_actions(before), 'reconcile seek position ' + target)
        current = exact()
        near_end = CASE in ('end-collision', 'near-end-no-collision') or float(target.lstrip('+')) >= 60
        if near_end:
            # Observe the LMS clock while the stale status is still held.
            reported = float(cli('time ?', mac)[-1])
            duration = float(cli('duration ?', mac)[-1])
        heard = seek_actions(before)
        if collision:
            collision.release()
            assert collision.injected >= 2000, collision.injected
        if CASE in ('relative-collision', 'end-collision'):
            stale.release()
            # Admission still sees stale elapsed time. The reconciled seek is what matters.
            assert stale.connected_seen
        after = log()[offset:]
        assert len(heard) == 1 and heard[0]['Unit'] == 'REL_TIME', heard
        assert sonos.position['TrackURI'] == uri, (uri, sonos.position)
        assert not any('relay fault=' in line or 'worker fault=' in line for line in after.splitlines())
        if plugin_fault.startswith('Slim::'):
            assert current.get('missing') and 'missing=' + current['missing'] in log(), log()
            assert 'reason=unsupported' in after and heard[0]['Target'] == '00:00:12', (heard, after)
            print('UNSUPPORTED AT START', diagnostic(log()), flush=True)
            return
        if fault_case == 'baseline':
            trace = fallback_commands(sonos, proxy, before, before_cli)
            Path(os.environ['FALLBACK_BASELINE']).write_text(json.dumps(trace))
            print('FALLBACK BASELINE', trace, flush=True)
            return
        if fault_case not in ('none', 'ahead-once'):
            if not STARTING:
                assert any(line.startswith('yeney: queue Exact Position seek fallback occurrence=') and
                           line.endswith(' reason=' + fault_reasons[fault_case])
                           for line in after.splitlines()), after
            trace = fallback_commands(sonos, proxy, before, before_cli)
            assert heard[0]['Target'] == '00:00:12', (heard, after)
            if baseline := os.environ.get('FALLBACK_BASELINE'):
                assert trace == json.loads(Path(baseline).read_text()), (trace, after)
            print('FALLBACK', fault_case, trace, diagnostic(after), flush=True)
            if dependency.exists():
                dependency.unlink()
                before_recovery = len(sonos.requests)
                old_log = len(log())
                cli('time 18', mac)
                wait_fast(lambda: seek_actions(before_recovery), 'renderer seek after supported answer')
                recovery = diagnostic(log()[old_log:])
                assert any('Exact Position available' in line for line in recovery), recovery
                assert any('Exact Position seek occurrence=' in line for line in recovery), recovery
                print('RECOVERY', recovery, flush=True)
            continue
        if CASE == 'collision':
            assert heard[0]['Target'] == '00:00:12', (heard, after)
        times = [r[3] for r in sonos.requests[before:] if r[0] == 'Seek']
        reported_offset = float(current.get('start_s', 'nan'))
        if near_end:
            # The speaker rounds down to whole seconds. A fractional seek near
            # the end can leave the LMS clock about 0.8 seconds off temporarily.
            assert reported <= duration, (reported, duration)
            if CASE == 'end-collision':
                assert reported == duration, (reported, duration)
            assert abs(float(target) - reported_offset) < .001, current
            print(f'NEAR END reported_s={reported} duration_s={duration}', flush=True)
            time.sleep(float(os.environ.get('CAP_SETTLE', '1.05')))
            result = clock_samples(c, 20)
        else:
            time.sleep(1.05)
            result = clock_samples(c)
        if CASE == 'offsets':
            assert abs(float(target) - reported_offset) < .001, current
        assert heard[0]['Target'] == f'00:{int(reported_offset)//60:02}:{int(reported_offset)%60:02}', (heard, current)
        print('SEEK', json.dumps(dict(asked=target, start_s=reported_offset, target=heard[0]['Target'],
                                     latency_ms=(times[0] - started) * 1000, diagnostics=diagnostic(after), **result)),
              flush=True)
        assert seek_actions(before) == heard, (target, seek_actions(before), log()[offset:])
        if CASE != 'offsets' or not STARTING:
            assert any(line.startswith('yeney: queue Exact Position seek occurrence=') and
                       line.endswith(f' start_ms={round(reported_offset * 1000)}')
                       for line in after.splitlines()), (heard, current, after)
            if fault_case == 'ahead-once':
                assert hooked and counters['requests'] >= 2, counters
        if not near_end:
            assert abs(result['median_ms']) <= 10 and result['within_30_pct'] >= 95, result


if __name__ == '__main__':
    with_fixture(run, PLUGIN_INSTALLED)
