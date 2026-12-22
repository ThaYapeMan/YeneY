"""Exercise device-test host selection with fake unit and journal output."""
import os
from pathlib import Path
import subprocess
import tempfile
tempfile.tempdir = (os.environ.get('TMPDIR') or '/var/tmp')
import shlex
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
script = (ROOT / "scripts/device-test.sh").read_text()
helpers = script[script.index("lms_from_exec_start() {"):script.index("# ------------------------------------------------------------------ main ---")]
assert "SCENARIOS=${SCENARIOS:-1 2 3 4 5 6 7}" in script
harness = r'''
set -uo pipefail
have() { return 0; }
mark() { printf '%s\n' "$*" >&2; return 1; } # logger failure must not erase a valid host
systemctl() {
    [[ $# == 4 && $1 == show && $2 == "$UNIT" && $3 == -p && $4 == ExecStart ]] || exit 97
    printf 'unit\n' >> "$CALLS"
    printf '%s\n' "$EXEC_START"
}
journalctl() {
    [[ $1 == -u && $2 == "$UNIT" ]] || exit 98
    if [[ $* == *'-n 500'* ]]; then
        printf 'recent\n' >> "$CALLS"
        printf '%s\n' "$RECENT"
    else
        [[ $# == 5 && $3 == --no-pager && $4 == -o && $5 == cat ]] || exit 99
        printf 'full\n' >> "$CALLS"
        printf '%s\n' "$FULL"
    fi
}
if resolve_lms_host "$CONFIG"; then
    printf '%s|%s\n' "$LMS" "$LMS_SOURCE"
else
    exit 1
fi
'''
with tempfile.TemporaryDirectory(prefix="sonos-device-script-") as tmp:
    config = Path(tmp) / "config"
    calls = Path(tmp) / "calls"
    cases = [
        ("explicit override", "override", "LMS_SERVER=config", "recent", "--server=unit", "full", "override|LMS override", []),
        ("config", "", "LMS_SERVER=config", "recent", "--server=unit", "full", "config|config LMS_SERVER", []),
        ("recent journal", "", "", "recent", "--server=unit", "full", "recent|recent unit journal", ["recent"]),
        ("unit equals", "", "", "", "--server=192.168.178.23", "full", "192.168.178.23|unit ExecStart --server", ["recent", "unit"]),
        ("unit separate", "", "", "", "--room Study --server lms.local", "full", "lms.local|unit ExecStart --server", ["recent", "unit"]),
        ("unit quoted host", "", "", "", '--server="lms.local"', "full", "lms.local|unit ExecStart --server", ["recent", "unit"]),
        ("full journal", "", "", "", "--room Study", "old-lms", "old-lms|full unit journal", ["recent", "unit", "full"]),
        ("missing server value", "", "", "", "--server --room Study", "old-lms", "old-lms|full unit journal", ["recent", "unit", "full"]),
        ("unknown host", "", "", "", "--room Study", "", None, ["recent", "unit", "full"]),
    ]
    for label, override, contents, recent, unit, full, expected, sources in cases:
        config.write_text(contents + "\n")
        calls.write_text("")
        env = {**os.environ, "LMS": override, "UNIT": "yeney@Study Room.service",
               "CONFIG": str(config), "CALLS": str(calls),
               "EXEC_START": "ExecStart={ path=/bridge ; argv[]=/bridge " + unit + " ; ignore_errors=no ; }",
               "RECENT": "LMS server from discovery: " + recent if recent else "unrelated status output",
               "FULL": "LMS server from discovery: obsolete\nLMS server from discovery: " + full if full else "unrelated status output"}
        result = subprocess.run(["bash", "-c", helpers + harness], env=env, capture_output=True, text=True)
        assert result.returncode == (0 if expected else 1), (label, result.stderr)
        assert result.stdout.strip() == (expected or ""), (label, result.stdout)
        assert calls.read_text().splitlines() == sources, (label, calls.read_text())
        if expected:
            host, source = expected.split("|")
            assert f"LMS host {host} (source: {source})" in result.stderr
        print(f"PASS: device-test LMS {label}, fallback order and source logging")
subprocess.run(["bash", "-n", str(ROOT / "scripts/device-test.sh")], check=True)
print("PASS: device-test syntax and default scenarios 1–7")

# Source the actual script's functions, stopping before its physical-device entry point.
import importlib.util
import sys
from unittest.mock import patch
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('device_auto', ROOT / 'scripts/device_test_auto.py')
auto = importlib.util.module_from_spec(spec)
spec.loader.exec_module(auto)
prefix = script[:script.index('# ------------------------------------------------------------------ main ---')]
# This is extracted code run with bash -c, which has no BASH_SOURCE stack.
prefix = prefix.replace(next(line for line in prefix.splitlines() if line.startswith('AUTO_HELPER=')),
                        'AUTO_HELPER='+shlex.quote(str(ROOT/'scripts/device_test_auto.py')))
with tempfile.TemporaryDirectory(prefix='sonos-auto-fixture-') as directory:
    env = {**os.environ, 'OUT': directory, 'AUTO': '1', 'QUICK': '0'}
    def run_shell(body, **overrides):
        return subprocess.run(['bash', '-c', prefix + '\n' + body],
                              env={**env, **overrides}, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    journal = ('Stream session: abc\nCreating new stream (21)\n'
               'PlaySqueezeBox: title=\'A real track\' art=\'\'\n'
               '| Title  A real track |\nspeaker URI: stream=21 session=abc\n')
    for extra, expected in [('', '21'), ('speaker URI: other spotify\n', ''),
                            ('speaker URI: stream=22 session=old\n', ''),
                            ('Stream session: restarted\n', '')]:
        result = run_shell('journal_tail() { printf "%s" "$JOURNAL"; }; speaker_stream', JOURNAL=journal+extra)
        assert result.returncode == 0 and result.stdout.strip() == expected, result
    result = run_shell('journal_tail() { printf "%s" "$JOURNAL"; }; speaker_stream',
                       JOURNAL='| Title  yeney.flac?session=abc&stream=99 |\n')
    assert result.stdout.strip() == ''
    print('PASS: device-test speaker URI parser uses real-title journal, clears external/stale/restarted streams')

    title = 'Just A Little Bit More (Extended)'
    for label, artist, song, expected in (
        ('title only', 'Mau P', title, 0),
        ('artist-title', 'Mau P', 'Mau P - ' + title, 0),
        ('empty artist', '', title, 0),
        ('empty artist with separator', '', ' - ' + title, 1),
        ('different song', 'Mau P', 'Mau P - False Need', 1),
        ('title substring', 'Mau P', 'Mau P - ' + title + ' Remix', 1),
        ('different case', 'Mau P', 'mau p - ' + title, 1),
        ('different artist', 'Mau P', 'Other artist - ' + title, 1),
    ):
        calls = Path(directory, 'title-status-calls')
        calls.write_text('')
        reply = f'fixture status - 1 tags%3Aa title%3A{quote(title, safe="")} artist%3A{quote(artist, safe="")}'
        result = run_shell(r'''
PLAYER=fixture
cli_raw() {
    [[ $* == "$PLAYER status - 1 tags:a" ]] || exit 97
    printf 'status\n' >> "$CALLS"
    printf '%s' "$REPLY"
}
journal_tail() {
    printf "Stream session: fixture\nCreating new stream (21)\nPlaySqueezeBox: title='%s' art=''\nspeaker URI: stream=21 session=fixture\n" "$SONG"
}
speaker_on_current_song
matched=$?
[[ $(wc -l < "$CALLS") == 1 ]] || exit 98
now_playing
exit "$matched"
''', CALLS=str(calls), REPLY=reply, SONG=song)
        assert result.returncode == expected, (label, result)
        assert result.stdout == f'LMS: "{title}" | bridge newest stream 21: "{song}" | speaker on stream 21: "{song}"', (label, result.stdout)
        print(f'PASS: device-test title match {label}; one shared status reply and unchanged now_playing output')

    for mode, quick, expected in [('0', '0', '1 2 3 4 5 6 7|3|120'), ('1', '0', '1 2 5 6 7|1|30'), ('0', '1', '1 2 5 6 7|1|30')]:
        result = run_shell('printf "%s|%s|%s" "$SCENARIOS" "$S2_ROUNDS" "$LONG_PAUSE"', AUTO=mode, QUICK=quick)
        assert result.stdout == expected, result
    result = run_shell('printf "%s|%s|%s" "$SCENARIOS" "$S2_ROUNDS" "$LONG_PAUSE"', SCENARIOS='7', S2_ROUNDS='2', LONG_PAUSE='90')
    assert result.stdout == '7|2|90'
    print('PASS: device-test AUTO/QUICK defaults and explicit overrides; manual defaults unchanged')

    result = run_shell('''
mark() { printf '=== %s\n' "$*"; }
python3() { printf '%s\n' "$*" >> "$OUT/commands"; }
auto_progress() { printf 'progress checked\n'; }
COORDINATOR_IP=192.0.2.7
prompt 'S2.1 press PAUSE in the Sonos app'
prompt 'S2.1 press PLAY in the Sonos app'
observe 'S2: error dialog?'
''')
    assert result.returncode == 0, result.stderr
    assert '=== AUTO device PAUSE sent' in result.stdout and '=== AUTO device PLAY sent' in result.stdout
    commands = (Path(directory)/'commands').read_text()
    assert 'command --host 192.0.2.7 --action Pause' in commands
    assert 'command --host 192.0.2.7 --action Play' in commands
    assert 'progress checked' in result.stdout and 'OBSERVED' not in result.stdout
    print('PASS: device-test AUTO prompts issue coordinator Pause/Play without reading stdin')

    for fail, code in [(False, 0), (True, 1)]:
        body = 'auto_record 1\n'
        if fail: body += 'auto_fail "CurrentTransportStatus=ERROR_NO_PLAYABLE_CONTENT"\n'
        body += 'auto_record 2\nAUTO_REASONS=()\nauto_record 5\nauto_record 6\nauto_record 7\nauto_summary\nexit "$AUTO_FAILED"'
        result = run_shell(body)
        assert result.returncode == code, result
        assert 'S1 | PASS |' in result.stdout and 'S5 | PASS |' in result.stdout
        assert ('S2 | FAIL | CurrentTransportStatus=ERROR_NO_PLAYABLE_CONTENT' in result.stdout) == fail
        if fail:
            (Path(tempfile.gettempdir()) / 'sonos-auto-summary.txt').write_text(result.stdout)
            print(result.stdout, end='')
    print('PASS: device-test AUTO summary exit 0 only when every scenario passes; recovery retains failure')

    # Run the actual main driver with all external I/O stubbed and closed stdin.
    # This exercises capture, scenario dispatch, summary and the EXIT trap together.
    main = script[script.index('# ------------------------------------------------------------------ main ---'):]
    stubs = r'''
have() { [[ $1 == python3 ]]; }
resolve_lms_host() { LMS=fixture; }
cli_raw() { printf 'title:Track%%20B\n'; }
resolve_track() { printf 1; }
start_capture() { :; }
snapshot() { :; }
mark() { printf '=== %s\n' "$*"; }
lms() { :; }
finish() { auto_summary; }
python3() { cat >/dev/null; printf '192.0.2.10\n'; }
./yeney() { :; }
auto_begin() { AUTO_REASONS=(); }
auto_end() { auto_record "$1"; }
scenario_1() { prompt 'S1 press PAUSE in the Sonos app'; observe 'S1 question'; }
scenario_2() { if [[ $FIXTURE_FAIL == 1 ]]; then auto_fail 'fixture error'; fi; }
'''
    # EUID is readonly; tests may be run by an ordinary developer, so omit only the root gate.
    main = main.replace('[[ $EUID -eq 0 ]] || fail "run as root (tcpdump and journal access)"', ':')
    for fail in ('0', '1'):
        result = run_shell(stubs + main, PLAYER='fixture', SCENARIOS='1 2', FIXTURE_FAIL=fail)
        assert result.returncode == int(fail), (result.stdout, result.stderr)
        assert 'scenario | PASS/FAIL | reason' in result.stdout
        assert 'Press Enter' not in result.stderr and '???' not in result.stderr
    print('PASS: device-test AUTO main driver and exit trap never prompt and preserve summary exit codes')

# SOAP bodies and destination are tested at the HTTP boundary, without network I/O.
import xml.etree.ElementTree as ET
for action in ('Pause', 'Play'):
    captured = []
    class Reply:
        def __enter__(self): return self
        def __exit__(self, *args): pass
        def read(self): return b'<Envelope><Body><Response/></Body></Envelope>'
    def request(req, timeout):
        captured.append((req, timeout))
        return Reply()
    with patch.object(auto.urllib.request, 'urlopen', request): auto.soap('192.0.2.10', action, 20)
    req, timeout = captured[0]
    assert req.full_url == 'http://192.0.2.10:1400/MediaRenderer/AVTransport/Control'
    assert req.get_header('Soapaction') == f'"{auto.SERVICE}#{action}"'
    root = ET.fromstring(req.data)
    command = root.find('{http://schemas.xmlsoap.org/soap/envelope/}Body')[0]
    assert command.tag == f'{{{auto.SERVICE}}}{action}'
    assert [(node.tag, node.text) for node in command] == [('InstanceID', '0')] + ([('Speed', '1')] if action == 'Play' else [])
    assert timeout == 20
print('PASS: device-test AUTO Pause/Play SOAP bodies, InstanceID, Speed, action headers and coordinator endpoint')
details = 'Study\tPlay:1\t192.0.2.10\tStudy\tStudy,Sonos Port\nSonos Port\tPort\t192.0.2.11\tStudy\tStudy,Sonos Port\n'
assert auto.coordinator(details, 'Sonos Port') == '192.0.2.10'
try: auto.coordinator('Unknown\t-\t-\t-\t-\n', 'Unknown')
except ValueError: pass
else: raise AssertionError('unknown coordinator accepted')
print('PASS: device-test AUTO resolves group coordinator, spaces in names, rejects unknown address')

class Clock:
    now = 0
    def clock(self): return self.now
    def sleep(self, seconds): self.now += seconds
for advance in (True, False):
    clock = Clock()
    def read_soap(*args, **kwargs): return {'RelTime': f'0:00:{clock.now if advance else 0}'}
    def read_lms(*args, **kwargs): return {'time': str(clock.now)}
    try:
        message = auto.progress('speaker', 'lms', 9090, 'player', clock=clock.clock, sleep=clock.sleep,
                                read_soap=read_soap, read_lms=read_lms)
    except RuntimeError as error:
        assert not advance and 'did not start increasing' in str(error)
    else: assert advance and 'audio continues' in message
    assert clock.now <= 16
print('PASS: device-test AUTO requires both clocks advance 3 s within 6 s, rejects stalled speaker')

with tempfile.TemporaryDirectory(prefix='sonos-uri-fixture-') as directory:
    executable = Path(directory) / 'test'
    subprocess.run(['g++', '-O2', '-Wall', '-I', str(ROOT / 'src'), '-I', str(ROOT / 'build'), '-I', str(ROOT),
                    str(ROOT / 'tests/speaker_uri_test.cpp'), str(ROOT / 'src/sonos-status.cpp'),
                    '-lcrypto', '-o', str(executable)], check=True)
    result = subprocess.run([str(executable)], capture_output=True, text=True, check=True)
    lines = result.stdout.splitlines()
    assert len(lines) == 3, lines
    assert lines[0].startswith('speaker URI: stream=21 session=')
    assert lines[1:] == ['speaker URI: other spotify', 'speaker URI: other unknown']
    print(result.stdout, end='')
print('PASS: bridge speaker URI log changes only, independent of title, shared by both adapters')

# The monitor fixture remains alive until the production cleanup requests
# termination. An explicit wakeup lets the test reap it without a signal.
monitor_fixture = r'''
[[ -p "$OUT/monitor-wakeup" ]] || mkfifo "$OUT/monitor-wakeup"
exec {fixture_monitor_fd}<>"$OUT/monitor-wakeup"
read -r -t 60 -u "$fixture_monitor_fd" & AUTO_MONITOR_PID=$!
fixture_monitor_pid=$AUTO_MONITOR_PID
kill() {
    if [[ $1 == "$fixture_monitor_pid" ]]; then
        printf '\n' >&"$fixture_monitor_fd"
    else
        builtin kill "$@"
    fi
}
trap 'kill "$fixture_monitor_pid"; wait "$fixture_monitor_pid" 2>/dev/null' EXIT
'''

# Production scenario completion must reject both SOAP status and journal errors.
with tempfile.TemporaryDirectory(prefix='sonos-auto-end-') as directory:
    env = {**os.environ, 'OUT': directory, 'AUTO': '1'}
    for status, journal, expected in [('OK', '', 0), ('ERROR_LOST_CONNECTION', '', 1),
                                       ('OK', 'UPnP ERROR_NO_PLAYABLE_CONTENT', 1)]:
        body = r'''
have() { return 1; }
COORDINATOR_IP=192.0.2.10
UNIT=fixture
AUTO_SINCE=now
AUTO_STATUS_FILE="$OUT/status"
printf '{"timestamp":1,"state":"PLAYING","status":"%s"}\n' "$STATUS" > "$AUTO_STATUS_FILE"
python3() {
    if [[ $2 == sample ]]; then
        printf '{"timestamp":2,"state":"PLAYING","status":"%s"}\n' "$STATUS"
    else
        command python3 "$REAL_HELPER" "${@:2}"
    fi
}
journalctl() { printf '%s' "$JOURNAL"; }
''' + monitor_fixture + r'''
auto_end 7
auto_summary
exit "$AUTO_FAILED"
'''
        result = subprocess.run(['bash', '-c', prefix + body], capture_output=True, text=True,
                                env={**env, 'STATUS': status, 'JOURNAL': journal, 'REAL_HELPER': str(ROOT / 'scripts/device_test_auto.py')})
        assert result.returncode == expected, result
        if expected: assert (status if status != 'OK' else journal) in result.stdout
print('PASS: device-test AUTO completion rejects non-OK transport text and scenario journal ERROR_*')

# Run the actual Python state operation with mocked SOAP, including error text.
for status in ('OK', 'ERROR_NO_PLAYABLE_CONTENT'):
    import io
    from contextlib import redirect_stdout
    with patch.object(sys, 'argv', ['auto', 'state', '--host', 'fixture']), \
         patch.object(auto, 'soap', return_value={'CurrentTransportState': 'PLAYING', 'CurrentTransportStatus': status}):
        if status == 'OK':
            output = io.StringIO()
            with redirect_stdout(output): auto.main()
            assert output.getvalue() == 'PLAYING\n'
        else:
            try: auto.main()
            except RuntimeError as error: assert status in str(error)
            else: raise AssertionError('bad transport status accepted')
print('PASS: device-test AUTO SOAP state check reports CurrentTransportStatus text')

with tempfile.TemporaryDirectory(prefix='sonos-auto-mark-') as directory:
    result = subprocess.run(['bash', '-c', prefix + r'''
have() { return 1; }
mark 'S2.1 POSITION RESTARTED: paused at 12s, now 0s'
mark 'S5a AUTO-START FAIL: speaker=STOPPED'
mark 'S1 CHECK OK: track title=FAILED'
auto_record 2
auto_summary
exit "$AUTO_FAILED"
'''], env={**os.environ, 'AUTO': '1', 'OUT': directory}, capture_output=True, text=True)
    assert result.returncode == 1, result
    assert 'POSITION RESTARTED' in result.stdout and 'AUTO-START FAIL' in result.stdout
    assert 'title=FAILED' not in result.stdout
print('PASS: device-test AUTO records position/setup failures without misclassifying track titles')

with tempfile.TemporaryDirectory(prefix='sonos-auto-s5-') as directory:
    body = r'''
have() { return 1; }
ROOM=Study; UNIT=fixture; PLAYER=fixture
TRACK_A_ID=1; TRACK_B_ID=2; TRACK_A_NAME=A; TRACK_B_NAME=B; TRACK_B_TITLE=B
fixture_state=PLAYING; fixture_stream=21
setup_playing_a() { return 0; }
prompt() { fixture_state=STOPPED; }
sonos_state() { printf '%s' "$fixture_state"; }
wait_s() { :; }; sleep() { :; }; snapshot() { :; }
auto_progress() { :; }
play_track() { fixture_state=PLAYING; fixture_stream=$NEW_STREAM; }
cli_raw() { printf 'title:%s\n' "$NEW_TITLE"; }
journal_tail() {
    printf "Creating new stream (21)\nPlaySqueezeBox: title='A' art=''\n"
    printf "Creating new stream (22)\nPlaySqueezeBox: title='B' art=''\n"
    printf 'speaker URI: stream=%s session=fixture\n' "$fixture_stream"
}
scenario_5
auto_record 5
auto_summary
exit "$AUTO_FAILED"
'''
    for stream, title, expected in [('22', 'B', 0), ('21', 'B', 1), ('22', 'A', 1)]:
        result = subprocess.run(['bash', '-c', prefix+body], capture_output=True, text=True,
                                env={**os.environ, 'AUTO': '1', 'OUT': directory,
                                     'NEW_STREAM': stream, 'NEW_TITLE': title})
        assert result.returncode == expected, (result.stdout, result.stderr)
print('PASS: device-test AUTO S5 requires a new speaker stream and LMS track B title')

# A fake systemd version returns stale records only when -n/--grep are used.
with tempfile.TemporaryDirectory(prefix='sonos-journal-reader-') as directory:
    base = Path(directory)
    journalctl = base / 'journalctl'
    journalctl.write_text(r'''#!/bin/bash
printf '%s\n' "$*" >> "$CALLS"
case "$*" in
    *--grep*|*' -n '*|*'-5min'*)
        printf "Stream session: old\nCreating new stream (1) for Sonos\nPlaySqueezeBox: title='Old title' art=''\nspeaker URI: stream=1 session=old\n" ;;
    *)
        printf "noise\nCreating new stream (2) for Sonos\nspeaker URI: stream=2 session=old\nStream session: fresh\nCreating new stream (5) for Sonos\nPlaySqueezeBox: title='Current title' art=''\nspeaker URI: stream=5 session=fresh\n" ;;
esac
''')
    journalctl.chmod(0o755)
    calls = base / 'calls'
    env = {**os.environ, 'OUT': directory, 'AUTO': '1', 'UNIT': 'yeney@Study.service',
           'PATH': directory + os.pathsep + os.environ['PATH'], 'CALLS': str(calls)}
    stale = subprocess.run(['journalctl', '-u', env['UNIT'], '-n', '600', '--grep=Creating'],
                           env=env, capture_output=True, text=True, check=True)
    assert 'stream (1)' in stale.stdout and 'stream (5)' not in stale.stdout
    calls.write_text('')
    body = r'''
START_EPOCH=1700000000; JOURNAL_SINCE="@$START_EPOCH"
mark() { printf '%s\n' "$*"; }
journal_tail
printf 'bridge=%s speaker=%s\n' "$(bridge_stream)" "$(speaker_stream)"
journal_self_check
JOURNAL_SINCE="-5min" journal_tail
'''
    result = subprocess.run(['bash', '-c', prefix+body], env=env, capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    assert 'bridge=5 speaker=5' in result.stdout and 'self-check OK' in result.stdout
    assert 'Stream session: fresh' in result.stdout and 'Stream session: old' in result.stdout
    recorded = calls.read_text().splitlines()
    assert all('--grep' not in line and ' -n ' not in line for line in recorded), recorded
    assert all('--since @1700000000' in line or '--since -5min' in line for line in recorded), recorded
    result = subprocess.run(['bash', '-c', prefix + r'''
s=1
journal_tail() { echo 'Creating new stream (1) for Sonos'; }
journal_self_check
echo SHOULD_NOT_CONTINUE
'''], env=env, capture_output=True, text=True)
    assert result.returncode == 1 and 'SHOULD_NOT_CONTINUE' not in result.stdout
    assert 'Journal reader self-check failed' in result.stderr and 'stream (5)' in result.stderr
    assert 'JOURNAL_SINCE="-5min" snapshot' in script
print('PASS: AUTO journal reader uses run epoch/local grep, startup -5min, session resets and aborts on stale reader')

# The speaker restarts at zero; LMS does not start until four seconds later.
for stalled in (False, True):
    clock = Clock()
    def speaker(*args, **kwargs):
        return {'RelTime': f'0:00:{0 if stalled else clock.now}'}
    def late_lms(*args, **kwargs):
        return {'time': str(23.5498 + max(0, clock.now - 4))}
    try:
        message = auto.progress('speaker', 'lms', 9090, 'player', clock=clock.clock,
                                sleep=clock.sleep, read_soap=speaker, read_lms=late_lms)
    except RuntimeError as error:
        assert stalled and clock.now == 10, (clock.now, error)
        message = str(error)
    else:
        assert not stalled and 7 <= clock.now <= 10
    assert 'speaker' in message and 'LMS' in message and '23.5498' in message
    print(message)
print('PASS: AUTO progress tolerates late LMS start, rejects stalled speaker after 10 s, reports measured values')

# Transient startup read failures consume the startup budget, not the measurement window.
clock = Clock()
def delayed_read(*args, **kwargs):
    if clock.now < 2: raise TimeoutError('held GET')
    return {'RelTime': f'0:00:{clock.now}'}
message = auto.progress('speaker', 'lms', 9090, 'player', clock=clock.clock, sleep=clock.sleep,
                        read_soap=delayed_read, read_lms=lambda *a, **k: {'time': str(clock.now)})
assert 'audio continues' in message and clock.now <= 16
# Both start, then the speaker stalls during the measurement window.
clock = Clock()
try:
    auto.progress('speaker', 'lms', 9090, 'player', clock=clock.clock, sleep=clock.sleep,
                  read_soap=lambda *a, **k: {'RelTime': f'0:00:{min(clock.now, .5)}'},
                  read_lms=lambda *a, **k: {'time': str(clock.now)})
except RuntimeError as error:
    assert 'did not advance 3 s within 6 s' in str(error) and clock.now <= 16
else: raise AssertionError('stalled measurement accepted')
print('PASS: AUTO progress retries startup reads and still enforces the following six-second advance window')

import json
samples = io.StringIO()
with patch.object(sys, 'argv', ['auto', 'monitor', '--host', 'fixture']), \
     patch.object(auto, 'soap', side_effect=[
         {'CurrentTransportState': 'PLAYING', 'CurrentTransportStatus': 'OK'},
         {'CurrentTransportState': 'STOPPED', 'CurrentTransportStatus': 'ERROR_NO_PLAYABLE_CONTENT'},
         OSError('no reply')]), \
     patch.object(auto.time, 'sleep', side_effect=[None, None, KeyboardInterrupt]), redirect_stdout(samples):
    try: auto.main()
    except KeyboardInterrupt: pass
records = [json.loads(line) for line in samples.getvalue().splitlines()]
assert len(records) == 3 and all('timestamp' in record for record in records)
assert records[0]['status'] == 'OK' and records[0]['state'] == 'PLAYING'
assert records[2]['error'] == 'no reply'
assert '1 GetTransportInfo samples: status OK' == auto.check_status_log(json.dumps(records[0]))
for contents, diagnostic in [('', 'cannot check'), (samples.getvalue(), 'ERROR_NO_PLAYABLE_CONTENT'),
                              ('not json', 'invalid record')]:
    try: auto.check_status_log(contents)
    except RuntimeError as error: assert diagnostic in str(error)
    else: raise AssertionError('missing or bad samples passed')
def status_log(*records):
    return '\n'.join(json.dumps(record) for record in records)


def timeout_sample(timestamp):
    return {'timestamp': timestamp, 'error': 'timed out'}


def ok_sample(timestamp):
    return {'timestamp': timestamp, 'state': 'PLAYING', 'status': 'OK'}


assert '1 SOAP timeout tolerated' in auto.check_status_log(status_log(timeout_sample(10), ok_sample(15.5)))
assert '2 SOAP timeouts tolerated' in auto.check_status_log(status_log(timeout_sample(10), timeout_sample(12), ok_sample(17)))
print('PASS: AUTO tolerates one or consecutive SOAP timeouts with OK recovery within 7 s of the first timeout')
for records in [
    (timeout_sample(10), ok_sample(17.1)),
    (ok_sample(10), timeout_sample(11)),
    (timeout_sample(10), dict(ok_sample(11), status='ERROR_NO_PLAYABLE_CONTENT')),
    (timeout_sample(10), timeout_sample(12), ok_sample(18)),
    (dict(timeout_sample(10), error='connection refused'), ok_sample(11)),
    (timeout_sample(10), dict(ok_sample(11), state='')),
]:
    try:
        auto.check_status_log(status_log(*records))
    except RuntimeError:
        pass
    else:
        raise AssertionError(f'Invalid timeout recovery passed: {records}')
print('PASS: AUTO rejects late, trailing, non-OK, missing-state and non-timeout failures')

print('PASS: AUTO monitor records timestamped OK/state/error samples; empty and malformed logs cannot pass')

with tempfile.TemporaryDirectory(prefix='sonos-empty-status-') as directory:
    result = subprocess.run(['bash', '-c', prefix + r'''
COORDINATOR_IP=fixture; UNIT=fixture; AUTO_SINCE=now
AUTO_STATUS_FILE="$OUT/status"; : > "$AUTO_STATUS_FILE"
python3() {
    if [[ $2 == sample ]]; then printf '{"timestamp":1,"state":"PLAYING","status":"OK"}\n';
    else command python3 "$REAL_HELPER" "${@:2}"; fi
}
journalctl() { :; }; mark() { :; }
''' + monitor_fixture + r'''
auto_end 1
auto_summary
exit "$AUTO_FAILED"
'''], env={**os.environ, 'AUTO': '1', 'OUT': directory,
           'REAL_HELPER': str(ROOT / 'scripts/device_test_auto.py')}, capture_output=True, text=True)
    assert result.returncode == 1, result
    assert 'cannot check: empty GetTransportInfo sample log' in result.stdout
print('PASS: AUTO empty monitor log fails scenario even when final synchronous sample is OK')

with tempfile.TemporaryDirectory(prefix='sonos-discovery-backend-') as directory:
    for selected in (None, 'yeney', 'own'):
      for fallback in ('0', '1'):
        calls = Path(directory) / 'calls'; calls.write_text('')
        env = {**os.environ, 'OUT': directory, 'FALLBACK': fallback, 'CALLS': str(calls),
               'REAL_HELPER': str(ROOT / 'scripts/device_test_auto.py')}
        env.pop('YENEY_UPNP', None)
        if selected is not None: env['YENEY_UPNP'] = selected
        result = subprocess.run(['bash', '-c', prefix + r'''
ROOM=Study
./yeney() {
    printf '%s %s\n' "$YENEY_UPNP" "$*" >> "$CALLS"
    printf 'UPnP layer: %s\n' "$YENEY_UPNP" >&2
    [[ $FALLBACK != 1 ]] || return 2
    printf 'Study\tPlay:1\t192.0.2.10\tStudy\tStudy\t02:11:22:33:44:55\n'
}
python3() { command python3 "$REAL_HELPER" "${@:2}"; }
discover_coordinator
'''], env=env, capture_output=True, text=True)
        assert result.returncode == (1 if fallback == '1' else 0), result
        if fallback == '0': assert result.stdout.strip() == '192.0.2.10', result
        if fallback == '0': assert 'UPnP layer:' not in result.stderr, result.stderr
        assert calls.read_text().splitlines() == [f'{selected or "yeney"} --list-rooms --details']
print('PASS: AUTO discovery defaults to yeney, honors yeney/own and reports failure without a backend retry')


with tempfile.TemporaryDirectory(prefix='sonos-diagnostics-') as directory:
    env = {**os.environ, 'OUT': directory, 'AUTO': '1', 'IDLE_SECS': '120', 'UNIT': 'fixture'}
    idle = r'''
setup_playing_a() { :; }
mark() { printf '%s\n' "$*"; }
lms() { [[ $* == stop ]] || exit 91; }
wait_s() { [[ $1 == 120 ]] || exit 92; }
journalctl() {
    [[ $* == *--since* && $* == *--until* ]] || exit 93
    printf '%s\n' 'stream 5: GET #8 headers: User-Agent=Sonos' 'unrelated'
    printf '%s\n' 'stream 5: GET #9 headers: Range=bytes=0-'
}
sonos_state() { printf '%s' "$STATE"; }
lms_mode() { printf '%s' "$MODE"; }
scenario_8
auto_record 8
auto_summary
exit "$AUTO_FAILED"
'''
    for state, mode, code in [('STOPPED', 'stop', 0), ('PLAYING', 'stop', 1), ('', 'stop', 1), ('STOPPED', 'play', 1)]:
        result = subprocess.run(['bash', '-c', prefix + idle], env={**env, 'STATE': state, 'MODE': mode}, capture_output=True, text=True)
        assert result.returncode == code, result
        assert 'GET #8 headers:' in result.stdout and 'GET #9 headers:' in result.stdout
        assert ('S8 | PASS |' if code == 0 else 'S8 | FAIL |') in result.stdout
    print('PASS: S8 sends only LMS stop, waits IDLE_SECS, reports all idle GETs and requires STOPPED plus LMS stop')

    for layer in ('yeney',):
        code = r'''
UNIT=fixture
systemctl() { printf '0123456789abcdef0123456789abcdef\n'; }
journalctl() {
    [[ $* == *'_SYSTEMD_INVOCATION_ID=0123456789abcdef0123456789abcdef'* ]] || exit 95
    printf 'UPnP layer: %s (alias own)\n' "$LAYER"
}
bridge_layer
[[ $BRIDGE_LAYER == "$LAYER" ]]
'''
        result = subprocess.run(['bash', '-c', prefix + code], env={**env, 'LAYER': layer}, capture_output=True, text=True)
        assert result.returncode == 0 and f'Bridge UPnP layer: {layer}' in result.stderr, result
    assert 'bridge_upnp_layer=$BRIDGE_LAYER' in script
    assert 'tcpdump -i any -s 512' in script and '"host $SONOS_IP or port 3483"' in script
    print('PASS: bridge layer comes from the current service invocation and is recorded; capture includes every speaker port at snaplen 512')

    repeat_stubs = stubs + r'''
bridge_layer() { BRIDGE_LAYER=yeney; }
auto_begin() { AUTO_REASONS=(); printf 'monitor=%s\n' "$1"; }
scenario_7() { if [[ $RUN_LABEL == '7#2' ]]; then auto_fail 'second run failed'; fi; }
'''
    result = subprocess.run(['bash', '-c', prefix + repeat_stubs + main],
                            env={**env, 'PLAYER': 'fixture', 'SCENARIOS': '7 7 7'}, capture_output=True, text=True)
    assert result.returncode == 1, result
    for number, status in [(1, 'PASS'), (2, 'FAIL'), (3, 'PASS')]:
        assert f'S7#{number} | {status} |' in result.stdout, result
        assert f'monitor=7#{number}' in result.stdout, result
    assert 'AUTO_STATUS_FILE="$OUT/auto-status-$1.log"' in script
    print('PASS: repeated scenarios have separate labels and monitor files; a failed run is retained in the summary')

# S9 runs the production main driver, CLI parsing, cleanup trap and archive step.
# Only physical I/O/capture and the separately tested analyser are substituted.
import tarfile
s9_stubs = r'''
UNIT=fixture
RG_HELPER=/fixture/replaygain_probe.py
have() { [[ $1 != logger && $1 != journalctl && $1 != systemctl && $1 != systemd-escape ]]; }
resolve_lms_host() { LMS=192.0.2.1; }
discover_coordinator() { printf '192.0.2.3'; }
bridge_layer() { BRIDGE_LAYER=yeney; }
start_capture() { :; }
snapshot() { :; }
cli_raw() {
    printf '%s\n' "$*" >> "$OUT/cli-calls"
    case "$*" in
        'version ?') printf 'version 9.0';;
        'titles 0 20 search:'*' tags:alY')
            printf 'titles 0 20 search:The%%20Lady%%20Is%%20A%%20Tramp tags:alY id:41603 title:The%%20Lady%%20Is%%20A%%20Tramp artist:Ella%%20Fitzgerald album:Ella '
            printf 'id:47145 title:The%%20Lady%%20Is%%20A%%20Tramp artist:Tony%%20Bennett%%20ft.%%20Lady%%20Gaga album:Duets%%20II '
            [[ $S9_CASE == title-missing ]] || printf 'replay_gain:-8.01 '
            printf 'id:999 title:The%%20Lady%%20Is%%20A%%20Tramp artist:Another album:Third '
            [[ $S9_CASE == title-missing ]] || printf 'replay_gain:0 '
            printf 'count:3';;
        'songinfo 0 100 track_id:123 tags:Y'|'songinfo 0 100 track_id:47145 tags:Y')
            [[ $S9_CASE != missing ]] && printf 'replay_gain:-8.01' || printf 'title:Untagged';;
        'fixture playerpref replayGainMode ?') printf 'fixture playerpref replayGainMode %s' "$(cat "$OUT/pref")";;
        'fixture playerpref replayGainMode '*)
            printf '%s' "${1##* }" > "$OUT/pref"; printf '%s' "$1";;
        'fixture playlistcontrol cmd:load track_id:123'|'fixture playlistcontrol cmd:load track_id:47145')
            [[ $S9_CASE != load-failure ]] || return 1
            printf '%s' "$1";;
        'fixture status 0 1 tags:') printf 'mode:play id:%s replay_gain:-8.01 time:25' "$RG_TRACK_ID";;
        'fixture stop'|'fixture pause 1') printf '%s' "$1";;
        *) printf 'Unexpected CLI: %s\n' "$*" >&2; return 1;;
    esac
}
s9_start_capture() {
    printf '%s\n' "$1" >> "$OUT/captures"
    : > "$1"; : > "$1.err"
}
s9_stop_capture() { :; }
wait_s() {
    printf '%s\n' "$1" >> "$OUT/waits"
    if [[ $1 == "$RG_SECS" && $S9_CASE == interrupt ]]; then kill -INT $$; fi
    if [[ $1 == "$RG_SECS" && $S9_CASE == terminate ]]; then kill -TERM $$; fi
}
python3() {
    if [[ $1 == -c ]]; then printf '192.0.2.1'; return; fi
    [[ $1 == "$RG_HELPER" && $* == *'--tag-db -8.01'* && $* == *'--effective-db -8.01'* ]] || return 95
    : > "$RG_DIR/s9-track.wav"; : > "$RG_DIR/s9-off.wav"
    if [[ $S9_CASE == analysis-failure ]]; then
        printf 'FAIL output difference: measured=0; sent=-8.01\nFAIL | measured=0 dB; sent=-8.01 dB\n'; return 1
    fi
    printf 'PASS run 1 sent gain: -8.01\nPASS run 2 sent gain: 0\nPASS output difference: -8.01\nPASS alignment: 1\nPASS | measured=-8.01 dB; sent=-8.01/0 dB; correlation=1\n'
}
'''
with tempfile.TemporaryDirectory(prefix='yeney-s9-script-') as directory:
    for mode in ('0', '1'):
        for case, expected, code in [('success', 'PASS', 0), ('analysis-failure', 'FAIL', 1),
                                     ('load-failure', 'INVALID', 1), ('missing', 'INVALID', 1),
                                     ('interrupt', 'INVALID', 130), ('terminate', 'INVALID', 130)]:
            out = Path(directory)/f'{mode}-{case}'
            out.mkdir(); (out/'pref').write_text('2')
            env = {**os.environ, 'OUT': str(out), 'AUTO': mode, 'SCENARIOS': '9', 'PLAYER': 'fixture',
                   'RG_SECS': '17', 'S9_CASE': case}
            env.pop('RG_TRACK', None)
            result = subprocess.run(['bash', '-c', prefix + s9_stubs + main], env=env,
                                    capture_output=True, text=True, timeout=20)
            assert result.returncode == code, (case, result)
            assert (out/'pref').read_text() == '2', (case, result)
            report = (out/'s9-report.txt').read_text()
            assert f'S9 | {expected} |' in result.stdout, (case, result)
            assert 'Press Enter' not in result.stderr and 'PROMPT' not in result.stderr
            calls = (out/'cli-calls').read_text()
            assert 'titles ' not in calls and 'songinfo 0 100 track_id:47145 tags:Y' in calls
            assert 'Just' not in calls and 'False' not in calls
            if case == 'missing':
                assert 'No ReplayGain on track' in report and 'playerpref' not in calls
            else:
                assert 'saved playerpref replayGainMode=2' in report
                assert 'restored playerpref replayGainMode=2' in report
                settings = [line.rsplit(' ', 1)[-1] for line in calls.splitlines()
                            if 'playerpref replayGainMode ' in line and not line.endswith('?')]
                assert settings == ([ '1', '0', '2'] if case in ('success', 'analysis-failure') else ['1', '2']), settings
            if case in ('success', 'analysis-failure'):
                assert (out/'waits').read_text().splitlines() == ['1', '17', '1', '1', '17', '1']
                assert [Path(s).name for s in (out/'captures').read_text().splitlines()] == ['s9-track.pcap', 's9-off.pcap']
                with tarfile.open(str(out)+'.tar.gz') as archive:
                    names = {Path(name).name for name in archive.getnames()}
                assert {'s9-report.txt', 's9-track.pcap', 's9-off.pcap', 's9-track.wav', 's9-off.wav'} <= names
            print(f'PASS: S9 AUTO={mode} {case}: preference restored, {expected}, no prompts, report archived')
    out = Path(directory)/'explicit'; out.mkdir(); (out/'pref').write_text('3')
    result = subprocess.run(['bash', '-c', prefix + s9_stubs + main],
        env={**os.environ, 'OUT': str(out), 'AUTO': '1', 'SCENARIOS': '9', 'PLAYER': 'fixture',
             'RG_TRACK': 'id:123', 'S9_CASE': 'success', 'RG_SECS': '25'}, capture_output=True, text=True)
    assert result.returncode == 0, result
    assert 'titles ' not in (out/'cli-calls').read_text()
    assert (out/'pref').read_text() == '3'
    assert 'playlistcontrol cmd:load track_id:123' in (out/'cli-calls').read_text()
    for case, code in [('success', 0), ('title-missing', 1)]:
        out = Path(directory)/f'title-{case}'; out.mkdir(); (out/'pref').write_text('2')
        result = subprocess.run(['bash', '-c', prefix + s9_stubs + main],
            env={**os.environ, 'OUT': str(out), 'AUTO': '1', 'SCENARIOS': '9', 'PLAYER': 'fixture',
                 'RG_TRACK': 'The Lady Is A Tramp', 'S9_CASE': case, 'RG_SECS': '25'},
            capture_output=True, text=True, timeout=20)
        assert result.returncode == code, result
        calls = (out/'cli-calls').read_text()
        assert 'titles 0 20 search:The%20Lady%20Is%20A%20Tramp tags:alY' in calls
        matches = (out/'s9-matches.txt').read_text()
        rows = matches.splitlines()
        assert len(rows) == 3 and rows[0] == 'id=41603 | title=The Lady Is A Tramp | artist=Ella Fitzgerald | album=Ella | replay_gain=none', matches
        assert 'artist=Tony Bennett ft. Lady Gaga | album=Duets II' in rows[1], matches
        assert 'id=999' in rows[2], matches
        report = (out/'s9-report.txt').read_text()
        if case == 'success':
            assert 'playlistcontrol cmd:load track_id:47145' in calls
            assert 'track_id:41603' not in calls and 'track_id:999' not in calls
            assert 'chosen id=47145' in report and 'first title match with ReplayGain (-8.01)' in report
            assert rows[1].endswith('replay_gain=-8.01') and rows[2].endswith('replay_gain=0')
        else:
            assert 'S9 | INVALID | No title match with ReplayGain' in result.stdout
            assert all(row in report and row in result.stderr for row in rows), result
            assert all(row.endswith('replay_gain=none') for row in rows)
            assert 'playerpref' not in calls and 'playlistcontrol' not in calls
        assert (out/'pref').read_text() == '2'
        with tarfile.open(str(out)+'.tar.gz') as archive:
            member = next(m for m in archive.getmembers() if m.name.endswith('/s9-matches.txt'))
            assert archive.extractfile(member).read().decode() == matches
    print('PASS: S9 default id:47145 and explicit id bypass search; title selects first tagged match; untagged matches listed INVALID; all matches archived')
    defaults = subprocess.run(['bash', '-c', prefix + 'printf "%s|%s" "$RG_TRACK" "$RG_SECS"'],
        env={k: v for k, v in {**os.environ, 'OUT': str(out)}.items() if k not in ('RG_TRACK', 'RG_SECS')},
        capture_output=True, text=True)
    assert defaults.stdout == 'id:47145|25', defaults
    assert 'tcpdump -i any -s 0 -U' in script
    assert '(host $RG_LMS_IP and tcp port 3483) or (dst host $COORDINATOR_IP and tcp src portrange 1400-1409)' in script
    assert 'S9 requires flac: apt-get install -y flac' in script
    print('PASS: S9 opt-in defaults, RG_TRACK title/id, RG_SECS, full-payload capture filter, mode 1 then 0 and required flac diagnostic')

with tempfile.TemporaryDirectory(prefix='yeney-s9-capture-') as directory:
    tmp = Path(directory)
    tcpdump = tmp/'tcpdump'
    tcpdump.write_text('''#!/usr/bin/env python3
import json, os, signal, sys, time
from pathlib import Path
Path(os.environ['CAPTURE_ARGS']).write_text(json.dumps(sys.argv[1:]))
if os.environ.get('CAPTURE_FAIL') == '1': sys.exit(1)
Path(sys.argv[sys.argv.index('-w')+1]).write_bytes(b'pcap fixture')
signal.signal(signal.SIGINT, lambda *_: sys.exit(0))
print('tcpdump: listening on any', file=sys.stderr, flush=True)
while True: time.sleep(.1)
''')
    tcpdump.chmod(0o755)
    env = {**os.environ, 'OUT': directory, 'PATH': directory+os.pathsep+os.environ['PATH'],
           'CAPTURE_ARGS': str(tmp/'args')}
    body = r'''
RG_LMS_IP=192.0.2.1; COORDINATOR_IP=192.0.2.3
s9_start_capture "$OUT/full.pcap" || exit 1
pid=$RG_CAPTURE_PID
s9_stop_capture || exit 2
[[ -z $RG_CAPTURE_PID ]] || exit 3
kill -0 "$pid" 2>/dev/null && exit 4
exit 0
'''
    result = subprocess.run(['bash', '-c', prefix+body], env=env, capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result
    import json
    args = json.loads((tmp/'args').read_text())
    assert args[:5] == ['-i', 'any', '-s', '0', '-U']
    assert args[-1] == '(host 192.0.2.1 and tcp port 3483) or (dst host 192.0.2.3 and tcp src portrange 1400-1409)'
    result = subprocess.run(['bash', '-c', prefix+body], env={**env, 'CAPTURE_FAIL': '1'}, capture_output=True, text=True, timeout=10)
    assert result.returncode == 1, result
    print('PASS: S9 real capture lifecycle waits for tcpdump readiness, uses snaplen 0/filter, flushes/reaps on stop, rejects startup failure')

    for case, message in [('flac', 'apt-get install -y flac'), ('no-pcap', 'remove NO_PCAP=1'), ('seconds', 'RG_SECS must be positive')]:
        out = tmp/case; out.mkdir(); (out/'pref').write_text('2')
        override = 'have() { [[ $1 != flac && $1 != logger && $1 != systemctl && $1 != systemd-escape ]]; }' if case == 'flac' else ''
        env = {**os.environ, 'OUT': str(out), 'AUTO': '0', 'SCENARIOS': '9', 'PLAYER': 'fixture',
               'S9_CASE': 'success', 'RG_SECS': '0' if case == 'seconds' else '25',
               'NO_PCAP': '1' if case == 'no-pcap' else '0'}
        result = subprocess.run(['bash', '-c', prefix+s9_stubs+override+'\n'+main], env=env, capture_output=True, text=True)
        assert result.returncode == 1 and message in result.stderr, result
        assert 'playerpref' not in (out/'cli-calls').read_text()
    print('PASS: S9 rejects missing flac, NO_PCAP and invalid RG_SECS before changing the player preference')

# Engine provenance must come from the current service invocation, not this shell.
with tempfile.TemporaryDirectory(prefix='yeney-player-report-') as directory:
    for actual, required, code in [('core', 'core', 0), ('unknown', 'core', 1),
                                   ('unknown', 'invalid', 1), ('core', '', 0)]:
        result = subprocess.run(['bash', '-c', prefix + r'''
UNIT=fixture
systemctl() { printf '0123456789abcdef0123456789abcdef\n'; }
journalctl() {
    [[ $* == *'_SYSTEMD_INVOCATION_ID=0123456789abcdef0123456789abcdef'* ]] || exit 95
    printf 'Player engine: yeney-%s\n' "$ACTUAL"
}
bridge_layer
auto_summary
exit "$AUTO_FAILED"
'''], env={**os.environ, 'OUT': directory, 'ACTUAL': actual, 'REQUIRE_PLAYER': required,
           'YENEY_PLAYER': 'not-the-service'}, capture_output=True, text=True)
        assert result.returncode == code, result
        assert f'player engine: {actual}' in result.stdout, result
        assert ('engine | FAIL |' in result.stdout) == bool(code)
    assert 'player_engine=$PLAYER_ENGINE' in script
    assert auto.player_engine('Player engine: yeney-core\n', 'core') == 'core'
    try:
        auto.player_engine('Player engine: yeney-unknown\n', 'core')
        raise AssertionError('mismatch accepted')
    except RuntimeError:
        pass
print('PASS: player engine journal provenance, required-mode mismatch, report and summary')

assert 'player engine: core' in auto.check_status_log(json.dumps({**ok_sample(1), 'player_engine': 'core'}))
