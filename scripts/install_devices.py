#!/usr/bin/env python3
"""Config-driven service installation. Tests inject paths and a command runner."""
from pathlib import Path
import runpy
import difflib
import hashlib
import queue
import re
import socket
import threading
import time
from urllib.parse import unquote
import os
import stat
import subprocess
import sys
import tempfile
import termios
import unicodedata

ROOM_STATE = runpy.run_path(str(Path(__file__).resolve().parent/'yeney_room_state.py'))

ROOM_HEADER = ('# Sonos rooms found on the network.\n'
               '# yes = bridge this room to LMS, no = ignore it.\n')
LMS_COMMENT = '# LMS host or IP (no port). Empty = automatic discovery on the local network.\n'
TRUE = {'yes', '1', 'true', 'on'}
FALSE = {'no', '0', 'false', 'off'}


def valid_room(name):
    return bool(name and not name.isspace() and not any(c in name for c in '=\r\n\0'))


def valid_server(value):
    return not any(c == ':' or c.isspace() or unicodedata.category(c).startswith('C') for c in value)


def arguments(args):
    server = None
    rooms = []
    non_interactive = False
    for arg in args:
        if arg.startswith('--server='):
            server = arg[len('--server='):]
            if not valid_server(server):
                raise ValueError('Server must have no port, whitespace or control characters.')
        elif arg in ('--yes', '--non-interactive'):
            non_interactive = True
        elif arg in ('--reconfigure', '--restart'):
            pass  # Applied when selecting rooms and planning service actions.
        elif arg.startswith('--'):
            raise ValueError('Usage: scripts/install-devices.sh [--server=<lms-host-or-ip>] [--yes|--non-interactive|--reconfigure] [--restart] [room ...]')
        elif not valid_room(arg):
            raise ValueError('Room names must be nonempty and cannot contain "=", newlines or NUL.')
        else:
            rooms.append(arg)
    return server, rooms, non_interactive


def setting(line):
    """Indentation is optional; everything after room. up to '=' is the name."""
    line = line.lstrip(' \t')
    if line.startswith(('#', ';')) or '=' not in line:
        return None
    key, value = line.rstrip('\r\n').split('=', 1)
    return key, value


def room_enable_key(key):
    return key.startswith('room.') and not key.rstrip(' \t\r').endswith(('.lms_volume', '.volume_max',
        '.YENEY_PODCAST_TITLE_PLAIN', '.YENEY_PODCAST_ARTIST_SHOW', '.YENEY_PODCAST_ALBUM_PUBLISHER',
        '.YENEY_QUEUE_FORMAT', '.YENEY_CONVERTED_JOIN'))


def parse_rooms(text, warn):
    rooms = {}
    for line in text.splitlines():
        entry = setting(line)
        if not entry or not room_enable_key(entry[0]):
            continue
        name, value = entry[0][5:], entry[1].strip().lower()
        if not valid_room(name):
            warn(f'Ignoring invalid room name {name!r}.')
            continue
        if name in rooms:
            warn(f'Duplicate room.{name}; the last value wins.')
        if value not in TRUE | FALSE:
            warn(f'Unknown value {entry[1]!r} for room.{name}; treating it as no.')
        rooms[name] = value in TRUE
    return rooms


def merge_config(text, discovered, enabled, server=None, answers=None):
    """Preserve all unmodified bytes, including comments, CRLF and unknown values."""
    lines = text.splitlines(keepends=True)
    existing = {entry[0][5:] for line in lines if (entry := setting(line))
                and room_enable_key(entry[0])}
    new = sorted(set(discovered) - existing)
    answers = answers or {}
    updates = {'room.' + name: 'yes' for name in enabled}
    updates.update({'room.' + name: 'yes' if value else 'no' for name, value in answers.items()})
    if server is not None:
        updates['LMS_SERVER'] = server
    seen = set()
    for i, line in enumerate(lines):
        entry = setting(line)
        if not entry or entry[0] not in updates:
            continue
        key = entry[0]
        ending = '\r\n' if line.endswith('\r\n') else '\n' if line.endswith('\n') else ''
        lines[i] = line.split('=', 1)[0] + '=' + updates[key] + ending
        seen.add(key)
    result = ''.join(lines)

    def append(line):
        nonlocal result
        if result and not result.endswith('\n'):
            result += '\n'
        result += line

    if server is not None and 'LMS_SERVER' not in seen:
        append(LMS_COMMENT + 'LMS_SERVER=' + server + '\n')
    additions = sorted((set(discovered) | set(enabled)) - existing)
    if additions and not existing:
        append(ROOM_HEADER)
    for name in additions:
        append('room.' + name + ('=yes\n' if answers.get(name, name in enabled) else '=no\n'))
    return result, new


def read_text(path):
    if not path.exists():
        return ''
    with path.open(encoding='utf-8', newline='') as file:
        return file.read()


def atomic_write(path, text, mode=0o644):
    previous = path.stat() if path.exists() else None
    fd, name = tempfile.mkstemp(prefix='.install.', dir=path.parent)
    try:
        with os.fdopen(fd, 'w', encoding='utf-8', newline='') as file:
            file.write(text)
            file.flush()
            os.fsync(file.fileno())
            os.fchmod(file.fileno(), stat.S_IMODE(previous.st_mode) if previous else mode)
            if previous and os.geteuid() == 0:
                os.fchown(file.fileno(), previous.st_uid, previous.st_gid)
        os.replace(name, path)
    finally:
        if os.path.exists(name):
            os.unlink(name)


def flush_pending_input(input_stream):
    if input_stream.isatty():
        try:
            termios.tcflush(input_stream.fileno(), termios.TCIFLUSH)
        except (OSError, ValueError, termios.error):
            pass


def quoted_input(value):
    # Keep ordinary text readable, but never emit terminal control characters.
    return '"' + ''.join('\\\\' if c == '\\' else '\\"' if c == '"'
                         else repr(c)[1:-1] if not c.isprintable() else c
                         for c in value) + '"'


def ask(prompt, input_stream, output):
    print(prompt, end='', file=output, flush=True)
    value = input_stream.readline()
    if not value:
        raise EOFError('Input closed; installation cancelled.')
    return value.rstrip('\r\n')


def ask_yes(prompt, default, input_stream, output):
    while True:
        original = ask(prompt, input_stream, output)
        answer = original.lower()
        if not answer:
            return default
        if answer in ('y', 'yes', 'n', 'no'):
            return answer in ('y', 'yes')
        print(f'Rejected {quoted_input(original)}: please answer y, n or press Enter.', file=output)


def lms_value(text):
    return next((entry[1].strip() for line in text.splitlines()
                 if (entry := setting(line)) and entry[0] == 'LMS_SERVER'), None)


def build_identity(repo, run):
    def git(*args):
        return run(['git', *args], cwd=repo, capture_output=True, text=True, check=True).stdout.strip()
    describe = git('describe', '--always', '--dirty')
    commit = git('rev-parse', 'HEAD')
    if git('status', '--porcelain', '--untracked-files=no'):
        commit += '-dirty'
    digest = hashlib.sha256((repo / 'yeney').read_bytes()).hexdigest()
    return describe, f'commit={commit}\nsha256={digest}\n'


def parse_details(text, warn):
    found = {}
    for line in text.splitlines():
        fields = line.split('\t')
        if len(fields) not in (5, 6, 7) or not valid_room(fields[0]):
            warn(f'Cannot represent discovered room details {line!r}; skipping it.')
            continue
        # Older bridges predate the optional address and link columns.
        fields.extend(['-'] * (7-len(fields)))
        name, model, ip, coordinator, members, mac, link = fields
        found.setdefault(name, (model, ip, coordinator, members.split(',') if members != '-' else [], mac, link))
    return found


def service_states(names, run):
    result = {}
    for room in sorted(names):
        unit = run(['systemd-escape', '--template=yeney@.service', '--', room],
                   capture_output=True, text=True, check=True).stdout.strip()
        if not unit or '\n' in unit:
            raise ValueError(f'Invalid systemd-escape result for {room!r}')
        active = run(['systemctl', 'is-active', '--quiet', unit]).returncode == 0
        enabled = run(['systemctl', 'is-enabled', '--quiet', unit]).returncode == 0
        result[room] = (unit, active, enabled)
    return result


def room_table(found, configured, states, output):
    offline = sorted(set(configured) - set(found))
    print(f'Sonos rooms found: {len(found)}' + (f', offline: {len(offline)}' if offline else ''), file=output)
    rows = [('Room', 'Model', 'IP', 'MAC', 'Link', 'Group', 'Bridge to LMS')]
    for name in sorted(set(found) | set(configured)):
        # Offline rooms have no current link observation.
        model, ip, coordinator, members, mac, link = found.get(name, ('-', '-', '-', [], '-', '-'))
        group = '-'
        if len(members) > 1:
            group = 'coordinator: ' + '+'.join(members) if coordinator == name else 'member of ' + coordinator
        bridge = ('yes, running' if states[name][1] else 'yes, stopped') if configured.get(name) else 'no'
        if name not in configured:
            bridge = 'new, not bridged'
        if name not in found:
            bridge = 'offline, ' + ('yes' if configured[name] else 'no')
        rows.append((name, model, ip, mac, link, group, bridge))
    widths = [max(len(row[i]) for row in rows) for i in range(len(rows[0]))]
    for row in rows:
        print('  '.join(value.ljust(width) for value, width in zip(row, widths)).rstrip(), file=output)


def service_plan(rooms, states, build_changed, build, server_changed, force, managed_changed=False):
    plan = {kind: [] for kind in ('Start', 'Restart', 'Stop', 'Keep', 'Enable')}
    reasons = []
    if force: reasons.append('forced')
    if build_changed: reasons.append('new build ' + build)
    if server_changed: reasons.append('LMS server changed')
    if managed_changed: reasons.append('managed units changed')
    for room, wanted in rooms.items():
        _, active, enabled = states[room]
        if wanted:
            if not active: plan['Start'].append(room)
            elif reasons: plan['Restart'].append(room)
            else: plan['Keep'].append(room)
            if active and not enabled: plan['Enable'].append(room)
        elif active or enabled:
            plan['Stop'].append(room)
    return plan, '; '.join(reasons)


def state_name(room):
    """Stable ASCII component, independent of systemd instance escaping."""
    ascii_name = unicodedata.normalize('NFKD', room).encode('ascii', 'ignore').decode().lower()
    slug = re.sub('[^a-z0-9]+', '-', ascii_name).strip('-')[:40].rstrip('-') or 'room'
    return slug + '-' + hashlib.sha256(room.encode('utf-8')).hexdigest()[:16]


def state_dropins(unit_dir, states):
    return {room: (unit_dir / (unit + '.d') / 'zz-yeney-state.conf',
                   '[Service]\nStateDirectory=\nStateDirectory=yeney/' + state_name(room) + '\n')
            for room, (unit, _, _) in states.items()}


def state_migrations(state_root, states):
    moves = []
    for room, (unit, _, _) in states.items():
        destination = state_root / state_name(room)
        candidates = [unit[len('yeney@'):-len('.service')], room]
        if room == 'Sonos Port': candidates.append('sonos-port')
        for name in dict.fromkeys(candidates):
            # Raw room names containing a slash never denote a direct old state directory.
            if name in ('.', '..') or '/' in name or name == destination.name: continue
            source = state_root / name
            if not source.exists() and not source.is_symlink(): continue
            if source.is_symlink():
                resolved, new = source.resolve(), destination.resolve()
                if resolved == new or new in resolved.parents: continue
            validate_state_move(source, destination)
            moves.append((room, source, destination))
    # Check collisions across multiple legacy locations before changing any service or file.
    seen = {}
    for _, source, destination in moves:
        for path in source.rglob('*'):
            target = destination / path.relative_to(source)
            if path.is_file() and target in seen and path.read_bytes() != seen[target].read_bytes():
                raise ValueError(f'Conflicting legacy room state: {path} and {seen[target]}')
            if path.is_file(): seen[target] = path
    return moves


def validate_state_move(source, destination):
    if source.is_symlink() or destination.is_symlink() or not source.is_dir():
        raise ValueError(f'Refusing unsafe state migration: {source} -> {destination}')
    for path in [source, *source.rglob('*')]:
        target = destination / path.relative_to(source)
        if path.is_symlink() or target.is_symlink():
            raise ValueError(f'Refusing symlink in room state: {path} -> {target}')
        if target.exists() and (path.is_dir() != target.is_dir() or
                                (path.is_file() and path.read_bytes() != target.read_bytes())):
            raise ValueError(f'Conflicting room state: {path} -> {target}; both preserved')


def move_state(source, destination):
    validate_state_move(source, destination)
    if not destination.exists():
        source.rename(destination)
        return
    for child in source.iterdir():
        target = destination / child.name
        if child.is_dir(): move_state(child, target)
        elif target.exists(): child.unlink()  # Preflight proved identical regular files.
        else: child.rename(target)
    source.rmdir()


def clean_legacy_status(state_root, rooms, run, output):
    def text(*args):
        return run(list(args), capture_output=True, text=True, check=True, timeout=5).stdout.strip()
    own = []
    for room in rooms:
        _, directory = ROOM_STATE['room_state'](room, text, state_base=state_root.parent,
                                                legacy_root=state_root)
        if directory == state_root: continue
        own.append(directory.resolve())
        stale = state_root / ('stream-pacing-' + room.encode().hex() + '.json')
        if stale.is_symlink() or stale.is_file():
            stale.unlink()
            print(f'Removed stale room status: {stale}', file=output)
    if not state_root.is_dir(): return
    for path in state_root.iterdir():
        if not path.is_symlink(): continue
        try: target = path.resolve()
        except (OSError, RuntimeError): continue
        if any(target == directory or directory in target.parents for directory in own):
            path.unlink()
            print(f'Removed stale room state symlink: {path}', file=output)


def state_workarounds(unit_dir, states, warn):
    removable = []
    exact = b'[Service]\nStateDirectory=\nStateDirectory=yeney/sonos-port'
    for room, (unit, _, _) in states.items():
        if room != 'Sonos Port': continue
        path = unit_dir / (unit + '.d') / 'statedir.conf'
        if not path.exists() and not path.is_symlink(): continue
        if not path.is_symlink() and not path.parent.is_symlink() and path.read_bytes() in (exact, exact + b'\n'):
            removable.append(path)
        else:
            warn(f'Leaving {path}: not the exact temporary StateDirectory workaround.')
    return removable


def player_overrides(unit_dir, states, output):
    removable = []
    exact = b'[Service]\nEnvironment=YENEY_PLAYER=core'
    for room, (unit, _, _) in states.items():
        directory = unit_dir / (unit + '.d')
        path = directory / 'player.conf'
        if not path.exists() and not path.is_symlink():
            continue
        try:
            contents = path.read_bytes() if not (directory.is_symlink() or path.is_symlink()) else None
        except OSError:
            contents = None
        if contents in (exact, exact + b'\n'):
            removable.append((room, path))
            print(f'Obsolete core selection override: remove {path}', file=output)
        else:
            print(f'Note: leaving {path}: content is not the exact single core setting.', file=output)
    return removable


def connected_players(reply):
    """Split wire tokens BEFORE URL decoding; names can contain spaces and colons."""
    connected = set()
    record = {}
    for token in reply.split():
        key, sep, value = unquote(token).partition(':')
        if key == 'playerindex':
            if record.get('connected') == '1' and 'playerid' in record: connected.add(record['playerid'].lower())
            record = {}
        if sep: record[key] = value
    if record.get('connected') == '1' and 'playerid' in record: connected.add(record['playerid'].lower())
    return connected


def check_lms(host, rooms, timeout=15, connect=socket.create_connection, identity=None):
    """One shared deadline, including DNS/connect/read, regardless of room count.

    Network work is in a daemon so even a stalled OS resolver cannot hold up install.
    The worker only reads LMS; it never mutates config or services.
    """
    if not rooms: return {}, ''
    if not host: return {}, 'no LMS host known'
    events, stop = queue.Queue(), threading.Event()
    deadline = time.monotonic() + timeout
    if identity is None:
        def identity(room):
            _, directory = ROOM_STATE['room_state'](room)
            return ROOM_STATE['player_identity'](room, directory)
    identities = {}
    wanted = set(rooms)
    def poll():
        try:
            while not stop.is_set() and time.monotonic() < deadline:
                current = {}
                for room in rooms:
                    try: current[room] = identity(room)
                    except (OSError, ValueError, KeyError, subprocess.SubprocessError): pass
                events.put(('identities', current))
                if stop.is_set() or time.monotonic() >= deadline: return
                remaining = max(0.001, deadline - time.monotonic())
                with connect((host, 9090), timeout=min(2, remaining)) as sock:
                    sock.settimeout(min(2, remaining))
                    sock.sendall(b'players 0 999\n')
                    data = b''
                    while b'\n' not in data:
                        sock.settimeout(max(0.001, min(2, deadline - time.monotonic())))
                        chunk = sock.recv(65536)
                        if not chunk: raise OSError('CLI connection closed')
                        data += chunk
                        if len(data) > 1024 * 1024: raise OSError('CLI reply too large')
                        if stop.is_set() or time.monotonic() >= deadline: return
                    seen = connected_players(data.split(b'\n', 1)[0].decode('utf-8', errors='replace'))
                    connected = {room for room, value in current.items() if value[0] in seen}
                    events.put(('seen', connected))
                    if wanted <= connected: return
                stop.wait(min(0.5, max(0, deadline - time.monotonic())))
        except OSError as error:
            events.put(('skip', f'port 9090 unreachable: {error}'))
    threading.Thread(target=poll, daemon=True).start()
    seen, skipped = set(), ''
    try:
        while wanted - seen:
            remaining = deadline - time.monotonic()
            if remaining <= 0: break
            try: kind, value = events.get(timeout=remaining)
            except queue.Empty: break
            if kind == 'skip':
                skipped = value
                break
            if kind == 'identities': identities.update(value)
            else: seen.update(value)
    finally:
        stop.set()
    return {room: f'LMS player "{identities[room][1]}" ' +
            ('connected' if room in seen else f'not seen after {timeout:g} s') if room in identities else 'LMS player identity unavailable'
            for room in rooms}, skipped


def install(repo, config_dir, unit_dir, args, run=subprocess.run, output=sys.stdout, errors=sys.stderr,
            input_stream=sys.stdin, lms_check=check_lms, state_root=Path('/var/lib/yeney')):
    prefs_options = [a.split('=', 1)[1] for a in args if a.startswith('--lms-prefs-dir=')]
    if len(prefs_options) > 1:
        raise ValueError('Specify --lms-prefs-dir only once')
    args = [a for a in args if not a.startswith('--lms-prefs-dir=')]
    prefs_record = config_dir / 'lms-prefs-dir'
    prefs = prefs_options[0] if prefs_options else read_text(prefs_record).strip()
    if prefs:
        runpy.run_path(str(repo / 'scripts/yeney-install-lms-icon'))['install_asset'](
            Path(prefs), repo / 'assets/sonos.svg', lambda text: print(text, file=output))
        config_dir.mkdir(parents=True, exist_ok=True)
        atomic_write(prefs_record, prefs + '\n')
    else:
        print('Material icon not installed: LMS prefs directory not configured. '
              'Use make install LMS_PREFS_DIR=/absolute/prefs/path, or run '
              '/usr/local/bin/yeney-install-lms-icon --lms-prefs-dir /absolute/prefs/path on the LMS host.', file=output)
    server, enabled, non_interactive = arguments(args)
    explicit = set(enabled)
    interactive = input_stream.isatty() and output.isatty() and not non_interactive
    warn = lambda message: print('Warning: ' + message, file=errors)
    build, identity = build_identity(repo, run)
    print(f'YeneY installer — build {build}', file=output)
    config, stamp = config_dir / 'config', config_dir / 'installed-build'
    original = read_text(config)
    configured = parse_rooms(original, warn)
    current_server = lms_value(original)
    discovered_server = ''
    try:
        result = run(['./yeney', '--find-server'], cwd=repo, capture_output=True, text=True)
        if result.returncode == 0 and valid_server(result.stdout.strip()):
            discovered_server = result.stdout.strip()
    except OSError as error:
        warn(f'LMS discovery failed ({error}).')
    if current_server is not None and discovered_server and current_server != discovered_server:
        warn(f'LMS config is {current_server or "<empty>"}; discovery found {discovered_server}. Keeping config unless overridden.')
    source = '--server' if server is not None else 'config' if current_server is not None else 'discovery' if discovered_server else 'none'
    if server is None and current_server is None: server = discovered_server
    shown = server if server is not None else current_server
    print(f'LMS server: {shown or "-"} ({source})', file=output)
    offer_keep = current_server is not None and bool(configured) and '--reconfigure' not in args
    keep = False

    def configure_server():
        nonlocal server
        while True:
            answer = ask(f'LMS server [{shown}]: ', input_stream, output)
            if not answer: break
            if valid_server(answer):
                server = answer
                break
            print(f'Rejected {quoted_input(answer)}: LMS server must be a host or IP without port or spaces.', file=output)

    try:
        if interactive and not offer_keep:
            flush_pending_input(input_stream)
            configure_server()
        found = {}
        try:
            discovery = run(['./yeney', '--list-rooms', '--details'], cwd=repo, capture_output=True, text=True)
            if discovery.returncode or not discovery.stdout.strip():
                warn('Room discovery failed; keeping the existing configuration. ' + discovery.stderr.strip())
            else:
                found = parse_details(discovery.stdout, warn)
        except OSError as error:
            warn(f'Room discovery failed ({error}); keeping the existing configuration.')
        legacy, migrated = config_dir / 'rooms', config_dir / 'rooms.migrated'
        migrate = legacy.exists() and not migrated.exists()
        if migrate:
            for name in read_text(legacy).splitlines():
                if not name.strip(): continue
                if not valid_room(name): raise ValueError(f'Cannot migrate room {name!r}; fix {legacy} first.')
                enabled.append(name)
        elif legacy.exists():
            warn(f'{migrated} already exists; ignoring {legacy} (migration already completed).')
        merged, new = merge_config(original, found, enabled, server)
        rooms = parse_rooms(merged, warn)
        states = service_states(rooms, run)
        room_table(found, configured, states, output)
        answers = {}
        def select(names):
            for room in sorted(set(names) - explicit):
                answers[room] = ask_yes(f'Bridge Sonos room "{room}" to LMS? ' +
                                        ('[Y/n] ' if rooms[room] else '[y/N] '),
                                        rooms[room], input_stream, output)
        if interactive:
            if offer_keep:
                flush_pending_input(input_stream)
                keep = ask_yes('Keep this configuration? [Y/n] ', True, input_stream, output)
                if not keep:
                    configure_server()
            if not keep:
                select(found)
        merged, new = merge_config(original, found, enabled, server, answers)
        rooms = parse_rooms(merged, warn)
        build_changed = read_text(stamp) != identity
        server_changed = (lms_value(merged) or '') != (current_server or '')
        state_units = state_dropins(unit_dir, states)
        state_changes = {room: (path, text) for room, (path, text) in state_units.items()
                         if read_text(path) != text}
        moves = state_migrations(state_root, states)
        workarounds = state_workarounds(unit_dir, states, warn)
        for room, source, destination in moves:
            print(f"Room state: move {source} -> {destination}", file=output)
        overrides = player_overrides(unit_dir, states, output)
        target = unit_dir / 'yeney@.service'
        template = read_text(repo / 'packaging/yeney@.service')
        if not template: raise ValueError('Missing packaging/yeney@.service')
        template_changed = read_text(target) != template
        pending = config_dir / 'unit-update-pending'
        units_changed = template_changed or bool(state_changes) or bool(overrides) or bool(workarounds) or pending.exists()
        plan, reason = service_plan(rooms, states, build_changed, build, server_changed,
                                    '--restart' in args, units_changed)
        for room, _, _ in moves:
            if rooms[room] and states[room][1] and room not in plan['Restart']:
                plan['Restart'].append(room)
                if room in plan['Keep']: plan['Keep'].remove(room)
                reason = reason or 'room state migration'
        print('Config:  ' + ('no changes' if merged == original else '\n' + ''.join(difflib.unified_diff(
            original.splitlines(keepends=True), merged.splitlines(keepends=True),
            fromfile='current config', tofile='proposed config'))), file=output)
        for kind, names in plan.items():
            if names:
                suffix = f' ({reason}); playback stops briefly' if kind == 'Restart' else ''
                print(f'{kind + ":":9}' + ', '.join(names) + suffix, file=output)
        if template_changed: print('Service template: install/update', file=output)
        if migrate: print('Migration: rooms → rooms.migrated', file=output)
        if build_changed: print('Build record: update installed-build', file=output)
        example_missing = not (config_dir/'device-suite.conf').exists()
        if example_missing:print('Device suite configuration: install example', file=output)
        actions = any(plan[kind] for kind in ('Start', 'Restart', 'Stop', 'Enable'))
        work = example_missing or merged != original or actions or template_changed or migrate or build_changed or bool(overrides) or bool(state_changes) or bool(moves) or bool(workarounds) or units_changed
        if not work:
            print('Nothing to do.', file=output)
        elif interactive and not keep and not ask_yes('Apply? [Y/n] ', True, input_stream, output):
            print('Cancelled; no changes applied.', file=output)
            return
    except (KeyboardInterrupt, EOFError):
        print('\nCancelled; no changes applied.', file=output)
        return
    if work:
        config_dir.mkdir(parents=True, exist_ok=True)
        try:
            with (config_dir/'device-suite.conf').open('x') as example:
                example.write((repo/'tests/device-suite.conf.example').read_text())
        except FileExistsError:
            pass
        if units_changed: atomic_write(pending, 'Managed unit update pending service actions.\n')
        if merged != original: atomic_write(config, merged)
        if migrate: os.replace(legacy, migrated)
        unit_dir.mkdir(parents=True, exist_ok=True)
        if template_changed:
            atomic_write(target, template)
        for room in dict.fromkeys(room for room, _, _ in moves):
            if states[room][1]: run(['systemctl', 'stop', states[room][0]], check=True)
        for _, source, destination in moves:
            move_state(source, destination)
        for path in workarounds:
            # Never remove an owner edit made after planning.
            if path in state_workarounds(unit_dir, states, lambda _: None): path.unlink()
        for path, text in state_changes.values():
            if path.is_symlink() or path.parent.is_symlink():
                raise ValueError(f"Refusing symlink state override: {path}")
            path.parent.mkdir(parents=True, exist_ok=True)
            atomic_write(path, text)
        for room, path in overrides:
            # Revalidate before unlink; custom edits and symlinks are preserved.
            if not path.is_symlink() and not path.parent.is_symlink() and path.read_bytes() in (
                    b'[Service]\nEnvironment=YENEY_PLAYER=core',
                    b'[Service]\nEnvironment=YENEY_PLAYER=core\n'):
                path.unlink()
            else:
                print(f'Note: leaving changed override {path}.', file=output)
        if units_changed or plan['Start'] or plan['Restart']:
            try:
                run(['systemctl', 'daemon-reload'], check=True)
            except subprocess.CalledProcessError as error:
                raise ValueError('systemctl daemon-reload failed; no rooms restarted; retry installation.') from error
        for kind in ('Stop', 'Enable', 'Start', 'Restart'):
            for room in plan[kind]:
                unit = states[room][0]
                if kind == 'Stop':
                    run(['systemctl', 'stop', unit], check=True)
                    run(['systemctl', 'disable', unit], check=True)
                elif kind == 'Enable':
                    run(['systemctl', 'enable', unit], check=True)
                elif kind == 'Start':
                    run(['systemctl', 'enable', '--now', unit], check=True)
                else:
                    run(['systemctl', 'restart', unit], check=True)
    for room, wanted in rooms.items():
        if not wanted:
            continue
        unit = states[room][0]
        if run(['systemctl', 'is-active', '--quiet', unit]).returncode:
            raise ValueError(f'{unit} is not active after installation.')
        loaded = {}
        for property_name in ('StateDirectory', 'Environment'):
            loaded[property_name] = run(['systemctl', 'show', '--property', property_name,
                                         '--value', unit], check=True, capture_output=True,
                                        text=True).stdout.strip()
        expected = 'yeney/' + state_name(room)
        if loaded['StateDirectory'] != expected:
            raise ValueError(f'{unit}: loaded StateDirectory {loaded["StateDirectory"]!r}, expected {expected!r}.')
        print(f'{unit}: active StateDirectory={loaded["StateDirectory"]} Environment={loaded["Environment"]}', file=output)
    if work:
        # Failed service actions or verification must never bless the installed build.
        if build_changed: atomic_write(stamp, identity)
        if units_changed: pending.unlink()
    clean_legacy_status(state_root, rooms, run, output)
    host = lms_value(merged) or discovered_server
    checks, skipped = lms_check(host, [room for room in rooms if rooms[room]])
    if skipped: print(f'LMS check skipped ({skipped})', file=output)
    width = max([len(room) for room in rooms] + [4])
    for room, wanted in rooms.items():
        active = run(['systemctl', 'is-active', '--quiet', states[room][0]]).returncode == 0
        state = ('restarted' if room in plan['Restart'] else 'running') if active else 'stopped' if wanted else 'disabled'
        print((f'{room:<{width}}  {state:<8}  ' + (checks.get(room, '') if not skipped else '')).rstrip(), file=output)
    if not rooms: print('No rooms configured.', file=output)
    disabled_new = [room for room in new if not rooms[room]]
    if disabled_new and not interactive:
        print(f'New rooms added as no: {", ".join(disabled_new)} — edit {config} or run sudo make install in a terminal.', file=output)
    print("Logs: journalctl -u 'yeney@*' -f", file=output)

def main():
    if os.geteuid() != 0:
        print('Error: Run as root.', file=sys.stderr)
        return 1
    repo = Path(__file__).resolve().parents[1]
    if not (repo / 'yeney').is_file():
        print('Error: Missing ./yeney; run make first.', file=sys.stderr)
        return 1
    try:
        install(repo, Path('/etc/yeney'), Path('/etc/systemd/system'), sys.argv[1:])
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f'Error: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
