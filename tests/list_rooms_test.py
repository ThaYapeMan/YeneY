import tempfile
import os
tempfile.tempdir = (os.environ.get('TMPDIR') or '/var/tmp')
"""Exercise the actual CLI with each discovery backend against a loopback speaker."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import os
import subprocess
import threading
import time
import sys
from link_pages import CASES, status
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parents[1]
SOAP = 'http://schemas.xmlsoap.org/soap/envelope/'

class Speaker(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args): pass

    def do_SUBSCRIBE(self):
        # Force SOAP topology fallback; no callback to a real device.
        self.send_response(412)
        self.send_header('Content-Length', '0')
        self.send_header('Connection', 'close')
        self.end_headers()

    do_UNSUBSCRIBE = do_SUBSCRIBE

    def do_GET(self):
        # The plain listing must never query optional diagnostics.
        if self.path.startswith('/status/'):
            self.server.pages_read.append(self.path)
            return status(self, self.server.pages)
        models = {'/study.xml': '<displayName>Play:1</displayName><modelName>Sonos Play:1</modelName>',
                  '/port.xml': '<modelName>Port</modelName>'}
        body = ('<root><device>' + models.get(self.path, '') + '</device></root>').encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        action = self.headers['SOAPAction'].strip('"').split('#')[1]
        self.server.actions.append(action)
        values = ''
        service = 'DeviceProperties'
        if action == 'GetZoneGroupState':
            service = 'ZoneGroupTopology'
            values = '<ZoneGroupState>' + escape(self.server.topology) + '</ZoneGroupState>'
        elif action == 'ListAvailableServices':
            service = 'MusicServices'
            values = '<AvailableServiceDescriptorList>&lt;Services/&gt;</AvailableServiceDescriptorList>'
        elif action == 'GetHouseholdID':
            values = '<CurrentHouseholdID>test</CurrentHouseholdID>'
        elif action == 'GetZoneInfo':
            values = '<SerialNumber>test</SerialNumber><SoftwareVersion>1</SoftwareVersion>'
        body = (f'<s:Envelope xmlns:s="{SOAP}"><s:Body><u:{action}Response '
                f'xmlns:u="urn:schemas-upnp-org:service:{service}:1">{values}'
                f'</u:{action}Response></s:Body></s:Envelope>').encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

def check_links(server, topology, args):
    # Give only one room the slow endpoint. Time the entire three-room listing.
    sys.path.insert(0, str(ROOT/'scripts'))
    import install_devices
    other = ThreadingHTTPServer(('127.0.0.9', 1400), Speaker)
    other.pages, other.pages_read = (None, None), []
    worker = threading.Thread(target=other.serve_forever)
    worker.start()
    try:
        server.topology = topology.replace('127.0.0.8', '127.0.0.9').replace('9:1400/study', '8:1400/study')
        times = []
        for case in CASES:
            server.pages = case
            start = time.monotonic()
            out = subprocess.run(args, capture_output=True, text=True, timeout=10, check=True).stdout
            times.append(time.monotonic()-start)
            print('details', times[-1], out, flush=True)
            rows = {r.split('\t')[0]: r.split('\t') for r in out.splitlines()}
            assert len(rows) == 3 and rows['Study'][6:] == [case[2]]
            found = install_devices.parse_details(out, lambda message: sys.exit(message))
            install_devices.room_table(found, {}, {}, sys.stdout)
        assert times[-1] <= times[0]+3, times
    finally:
        other.shutdown()
        other.server_close()
        worker.join()


# Use a distinct loopback address so a local listener on 127.0.0.1:1400 is harmless.
server = ThreadingHTTPServer(('127.0.0.8', 1400), Speaker)
server.pages_read = []
server.pages = (None, None)
thread = threading.Thread(target=server.serve_forever)
thread.start()
try:
    topology = (ROOT / 'tests/fixtures/topology.xml').read_text()
    duplicate = ('<ZoneGroup Coordinator="DUPLICATE" ID="duplicate"><ZoneGroupMember '
                 'UUID="DUPLICATE" ZoneName="Study" Location="http://127.0.0.8:1400/xml/device_description.xml"/>'
                 '</ZoneGroup>')
    topology = topology.replace('</ZoneGroups>', duplicate + '</ZoneGroups>')
    for backend in ('yeney', 'own', None):
        for empty in (False, True):
            server.topology = '<ZoneGroupState><ZoneGroups/></ZoneGroupState>' if empty else topology
            server.actions = []
            env = dict(os.environ)
            env.pop('YENEY_UPNP', None)
            if backend is not None: env['YENEY_UPNP'] = backend
            result = subprocess.run([str(ROOT / 'yeney'), '--list-rooms', '--ip=127.0.0.8'],
                                    env=env, capture_output=True, text=True, timeout=30)
            assert result.returncode == (2 if empty else 0), result
            assert result.stdout == ('' if empty else 'Living & Dining\nSonos Port\nStudy\n'), result
            if empty: assert 'No Sonos rooms found.' in result.stderr, result
            expected_backend = 'yeney (alias own)' if backend == 'own' else backend or 'yeney'
            assert f'UPnP layer: {expected_backend}\n' in result.stderr
            assert 'Stream session:' not in result.stderr and 'YENEY_PAUSE=' not in result.stderr
            assert 'GetZoneGroupState' in server.actions, server.actions
            assert set(server.actions) <= {'GetZoneGroupState', 'GetHouseholdID', 'GetZoneInfo', 'ListAvailableServices'}, server.actions
            print(f'PASS: --list-rooms backend={backend or "default"} empty={empty}: exact sorted unique rooms, group member, --ip, exit status and clean stdout')
    topology = (ROOT / 'tests/fixtures/topology.xml').read_text()
    for ip, path in (('1', 'study'), ('2', 'port'), ('3', 'unknown'), ('4', 'bonded')):
        topology = topology.replace(f'127.0.0.{ip}:1400/xml/device_description.xml', f'127.0.0.8:1400/{path}.xml')
    topology = topology.replace('ZoneName="Study"/>', 'ZoneName="Study"><Satellite UUID="RINCON_02ABCDEF012301400" ZoneName="Sub" Location="http://127.0.0.8:1400/sub.xml"/></ZoneGroupMember>')
    assert not server.pages_read
    expected = ('Living & Dining\t-\t127.0.0.8\tLiving & Dining\tLiving & Dining\t-\n'
                'Sonos Port\tPort\t127.0.0.8\tStudy\tStudy,Sonos Port\t66:77:88:99:aa:bb\n'
                'Study\tPlay:1\t127.0.0.8\tStudy\tStudy,Sonos Port\t00:11:22:33:44:55\n')
    expected = ''.join(row+'\t-\n' for row in expected.splitlines())
    for backend in ('yeney', 'own'):
        server.topology = topology
        result = subprocess.run([str(ROOT / 'yeney'), '--list-rooms', '--details', '--ip=127.0.0.8'],
                                env=dict(os.environ, YENEY_UPNP=backend), capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and result.stdout == expected, result
        print(f'PASS: --list-rooms --details backend={backend}: model fallback, unknown model, groups, room device and satellites')
    print(result.stdout, end='')
    for invalid in ('DEVICE_00112233445501400', 'RINCON_00112233445Z01400'):
        server.topology = topology.replace('RINCON_OTHER', invalid)
        check = subprocess.run(result.args, capture_output=True, text=True, timeout=30, check=True)
        assert check.stdout == expected, check
    check_links(server, topology, result.args)
    (Path(tempfile.gettempdir()) / 'sonos-room-details.txt').write_text(result.stdout)

finally:
    server.shutdown()
    server.server_close()
    thread.join()
