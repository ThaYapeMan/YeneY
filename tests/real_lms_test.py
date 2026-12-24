"""Real, temporary LMS plus real yeney and loopback Sonos. Never owner endpoints.

The LMS distribution is downloaded, not vendored. GPL server/reference code is
never incorporated into the bridge. Every spawned process is reaped on failure.
"""
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import json
import os
import re
from pathlib import Path
import select
import signal
import socket
import socketserver
import struct
import subprocess
import sys
import tarfile
import tempfile
tempfile.tempdir = (os.environ.get('TMPDIR') or '/var/tmp')
import threading
import time
from urllib.parse import quote, unquote
from urllib.request import urlopen
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tests'))
from queue_binary_test import Coordinator, Device, HTTP, wav, alac
from decoders_test import alac_parts, mp4
from length_test import alac as length_alac
from hires_audio import pcm as hires_pcm, wave as hires_wave, alac as hires_alac, raw24
import numpy as np
CACHE=Path(os.environ.get('YENEY_TEST_CACHE',Path.home()/'.cache/yeney-test')).expanduser()
CACHE.mkdir(parents=True,exist_ok=True)
LMS_HOME=Path(os.environ.get('YENEY_REAL_LMS_HOME',CACHE/'real-lms-9.1.1'))
OWNER_CLI=[]
radio_only = os.environ.get('YENEY_REAL_LMS_RADIO_ONLY') == '1'
# Optional hooks supplied by the Exact Position scenarios.
exact_position_scenario = globals().get('exact_position_scenario')
setup_exact_position = globals().get('setup_exact_position')
bridge_environment = globals().get('bridge_environment', {})
direct_slimproto = globals().get('direct_slimproto', False)
URL='https://downloads.lms-community.org/LyrionMusicServer_v9.1.1/lyrionmusicserver-9.1.1.tgz'

class Tap:
    def __init__(self):
        self.listener=socket.socket();self.listener.bind(('127.0.0.1',0));self.listener.listen(2);self.listener.settimeout(.1)
        self.port=self.listener.getsockname()[1];self.closed=False;self.sockets=[];self.records=[];self.errors=[]
        self.order = None
        self.http_gate = None
        self.replay = os.environ.get('YENEY_FULLQ_PRESSURE_REPLAY') == '1'
        self.hold_control = threading.Event()
        self.held_start = threading.Event()
        self.release_control = threading.Event()
        if self.replay:
            from navigation_http_gate import NavigationHTTPGate
            self.http_gate = NavigationHTTPGate(hold_request=1, truncate_held=True)
        if os.environ.get('YENEY_REAL_LMS_NAV_ONLY') == '1':
            from navigation_http_gate import NavigationHTTPGate
            self.http_gate = NavigationHTTPGate(hold_request=1)
        nav_case = os.environ.get('YENEY_NAV_CASE', '')
        if os.environ.get('YENEY_REAL_LMS_NAV_INVARIANTS') == '1' and (nav_case.startswith('R-') or nav_case in ('A2', 'S2', 'S3', 'S3-fixed', 'B1', 'B2', 'F1', 'F3', 'D1')):
            from navigation_http_gate import NavigationHTTPGate
            self.http_gate = NavigationHTTPGate(hold_request=0 if nav_case == 'D1' else 2 if nav_case == 'A2' else 1,
                                                hold_following=nav_case in ('R-far', 'R-producing'))
            if os.environ.get('YENEY_NAV_MEDIA') and os.environ.get('YENEY_NAV_CASE') == 'S2':
                self.http_gate.prefix_limit = (8 if os.environ.get('YENEY_NAV_MEDIA', '').startswith('converted') else 2) * 1024 * 1024
        self.worker=threading.Thread(target=self.run);self.worker.start()
    def run(self):
        try:
            while not self.closed:
                try:client,_=self.listener.accept()
                except socket.timeout:continue
                try:
                    peer=socket.create_connection(('127.0.0.1',3483),timeout=3)
                except OSError:
                    client.close()
                    if exact_position_scenario:
                        continue
                    raise
                if exact_position_scenario:
                    for endpoint in (client, peer):
                        endpoint.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.sockets += [client,peer];buffers={client:bytearray(),peer:bytearray()}
                held_packets = []
                while not self.closed:
                    if self.release_control.is_set() and held_packets:
                        client.sendall(b''.join(held_packets))
                        held_packets.clear()
                    ready,_,_=select.select([client,peer],[],[],.1)
                    ended=False
                    for source in ready:
                        data=source.recv(65536)
                        if not data:ended=True;break
                        target=peer if source is client else client
                        if not exact_position_scenario and (source is client or self.http_gate is None):target.sendall(data)
                        buffer=buffers[source];buffer.extend(data)
                        while len(buffer)>=(8 if source is client else 2):
                            header=8 if source is client else 2
                            size=struct.unpack('!I',buffer[4:8])[0] if source is client else struct.unpack('!H',buffer[:2])[0]
                            if len(buffer)<header+size:break
                            packet=bytes(buffer[:header+size]);del buffer[:header+size]
                            op=packet[:4].decode() if source is client else packet[2:6].decode()
                            body=packet[8:] if source is client else packet[6:]
                            record=dict(direction='player' if source is client else 'server',op=op,when=time.monotonic(),body=body.hex())
                            if op=='STAT':record['event']=body[:4].decode()
                            if op=='strm':record['command']=chr(body[0])
                            if source is peer and self.http_gate is not None:
                                if op == 'strm' and body[:1] == b's':
                                    assert struct.unpack('!H', body[18:20])[0] == 9000
                                    packet = packet[:24] + struct.pack('!H', self.http_gate.port) + packet[26:]
                                    record['http_gate_port'] = self.http_gate.port
                                if (self.replay and self.hold_control.is_set() and
                                    not self.release_control.is_set() and op == 'strm' and
                                    record['command'] in ('q', 's')):
                                    held_packets.append(packet)
                                    record['held'] = True
                                    if record['command'] == 's':
                                        self.held_start.set()
                                else:
                                    target.sendall(packet)
                            elif exact_position_scenario:
                                if self.order:
                                    self.order.packet(record, packet, target)
                                else:
                                    target.sendall(packet)
                            self.records.append(record)
                    if ended:break
                client.close();peer.close()
        except OSError as e:
            if not self.closed:self.errors.append(str(e))
    def report_full_paused(self):
        # Controlled protocol stimulus: reproduce the real server's remote
        # buffer-full pause branch without needing a 33-minute download.
        record=next(r for r in reversed(self.records) if r['op']=='STAT')
        body=bytearray.fromhex(record['body']);body[:4]=b'STMp'
        body[11:15]=body[7:11]
        self.sockets[-1].sendall(b'STAT'+struct.pack('!I',len(body))+body)
        self.records.append(dict(direction='player',op='STAT',event='STMp',when=time.monotonic(),
                                 body=body.hex(),stimulus='remote-buffer-full-paused'))
    def close(self):
        self.closed=True;self.worker.join(4);self.listener.close()
        for s in self.sockets:s.close()
        assert not self.worker.is_alive(), 'SlimProto proxy did not stop'
        if self.http_gate is not None:self.http_gate.close()

class CLIProxy(socketserver.ThreadingTCPServer):
    allow_reuse_address=True
    daemon_threads=True
    def __init__(self):
        self.records=[];self.closing=False;owner=self
        class Handler(socketserver.StreamRequestHandler):
            def handle(self):
                wire=self.rfile.readline()
                if not wire:return
                hook=getattr(owner,'request_hook',None)
                if hook:
                    replacement=hook(wire)
                    if replacement is not None:
                        owner.records.append(dict(request=wire.decode().strip(),reply=replacement.decode().strip(),when=time.monotonic()))
                        self.wfile.write(replacement)
                        return
                response=bytearray()
                with socket.create_connection(('127.0.0.1',19090),timeout=30) as peer:
                    peer.sendall(wire)
                    if wire.strip()==b'listen 1':
                        peer.settimeout(.1)
                        while not owner.closing:
                            try:chunk=peer.recv(65536)
                            except socket.timeout:continue
                            if not chunk:break
                            self.wfile.write(chunk);self.wfile.flush()
                        return
                    while not response.endswith(b'\n'):
                        chunk=peer.recv(65536)
                        if not chunk:break
                        response.extend(chunk)
                owner.records.append(dict(request=wire.decode().strip(),reply=response.decode().strip(),when=time.monotonic()))
                self.wfile.write(response)
        super().__init__(('127.0.0.1',9090),Handler)
        self.worker=threading.Thread(target=self.serve_forever);self.worker.start()
    def close(self):self.closing=True;self.shutdown();self.server_close();self.worker.join()

class Remote:
    def __init__(self,body,kind="flac",endless=False,unknown_length=False):
        if endless and kind=='mp3':
            # Repeated file metadata must not cap an unbounded radio source.
            for marker in (b'Xing',b'Info'):
                at=body.find(marker,0,4096)
                if at>=0:
                    body=body[:at]+bytes(4)+body[at+4:]
                    break
        class Handler(BaseHTTPRequestHandler):
            def log_message(self,*args):pass
            def do_HEAD(self):self.respond(False)
            def do_GET(self):self.respond(True)
            def respond(self,content):
                self.send_response(200);self.send_header('Content-Type','audio/mpeg' if kind=='mp3' else 'audio/flac')
                if not endless and not unknown_length:self.send_header('Content-Length',str(len(body)))
                else:self.send_header('icy-name','Loopback endless radio')
                self.end_headers()
                if content:
                    try:
                        while True:
                            self.wfile.write(body);self.wfile.flush()
                            if not endless:break
                            time.sleep(.03)
                    except (BrokenPipeError,ConnectionResetError):pass
        self.server=ThreadingHTTPServer(('127.0.0.1',0),Handler)
        self.url='http://127.0.0.1:'+str(self.server.server_port)+'/test-radio.'+kind
        self.worker=threading.Thread(target=self.server.serve_forever);self.worker.start()
    def close(self):self.server.shutdown();self.server.server_close();self.worker.join()

def cli(command,player=''):
    wire=(player+' ' if player else '')+command
    with socket.create_connection(('127.0.0.1',19090),timeout=30) as sock:
        sock.sendall((wire+'\n').encode());data=bytearray()
        while not data.endswith(b'\n'):
            chunk=sock.recv(65536)
            if not chunk:raise AssertionError('LMS closed CLI for '+wire)
            data.extend(chunk)
    OWNER_CLI.append(dict(request=wire,reply=data.decode().strip(),when=time.monotonic()))
    return [unquote(t) for t in data.decode().strip().split()]

def wait(predicate, timeout=15, label='evidence'):
    end=time.monotonic()+timeout
    while time.monotonic()<end:
        if predicate():return
        time.sleep(.05)
    raise AssertionError('real LMS deadline: '+label)

def stop(proc):
    if proc is None:return
    try:os.killpg(proc.pid,signal.SIGTERM)
    except ProcessLookupError:pass
    try:proc.wait(10)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid,signal.SIGKILL);proc.wait()

def install():
    if (LMS_HOME/'slimserver.pl').is_file():
        print('REAL LMS cache reused: '+str(LMS_HOME),flush=True)
        return
    LMS_HOME.mkdir(parents=True,exist_ok=True)
    archive=LMS_HOME/'distribution.tgz'
    with urlopen(URL,timeout=60) as source,archive.open('wb') as out:
        while chunk:=source.read(1024*1024):out.write(chunk)
    with tarfile.open(archive) as tar:
        prefix=tar.getmembers()[0].name.split('/')[0]+'/'
        for member in tar.getmembers():
            if not member.name.startswith(prefix):continue
            member.name=member.name[len(prefix):]
            if member.name:tar.extract(member,LMS_HOME,filter='data')

def perl_environment(base):
    prefix=Path(os.environ.get('YENEY_REAL_LMS_PERL5',CACHE/'real-lms-perl5'))
    env=dict(os.environ,PERL5LIB=str(prefix/'lib/perl5')+':'+os.environ.get('PERL5LIB',''),PERL_MM_USE_DEFAULT='1')
    probe=['perl','-MIO::Socket::SSL','-MNet::SSLeay','-e','print "Perl SSL $IO::Socket::SSL::VERSION / $Net::SSLeay::VERSION\\n"']
    if subprocess.run(probe,env=env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode:
        build=base/'perl-build';build.mkdir()
        urls=('https://cpan.metacpan.org/authors/id/C/CH/CHRISN/Net-SSLeay-1.96.tar.gz',
              'https://cpan.metacpan.org/authors/id/S/SU/SULLR/IO-Socket-SSL-2.099.tar.gz')
        with (base/'perl-install.log').open('w') as log:
            for index,url in enumerate(urls):
                archive=build/f'{index}.tgz'
                with urlopen(url,timeout=60) as source,archive.open('wb') as out:
                    while chunk:=source.read(1024*1024):out.write(chunk)
                with tarfile.open(archive) as tar:
                    root=build/tar.getmembers()[0].name.split('/')[0]
                    tar.extractall(build,filter='data')
                for command in (['perl','Makefile.PL','INSTALL_BASE='+str(prefix)],['make','-j4'],['make','install']):
                    print('$ '+' '.join(command),file=log,flush=True)
                    subprocess.run(command,cwd=root,env=env,stdin=subprocess.DEVNULL,stdout=log,stderr=subprocess.STDOUT,check=True)
    result=subprocess.run(probe,env=env,capture_output=True,text=True,check=True)
    print('REAL LMS private dependency: '+result.stdout.strip(),flush=True)
    return env

from test_storage import succeeded, workspace
base=workspace('real-lms')
print('REAL LMS transcript directory: '+str(base),flush=True)
install()
if setup_exact_position:
    setup_exact_position(base)
perl_env=perl_environment(base)
for name in ('library','prefs/plugin','cache','log','playlists'): (base/name).mkdir(parents=True,exist_ok=True)
study_pacing = os.environ.get('YENEY_QUEUE_PACING_STUDY')
mixed_rows = os.environ.get('YENEY_QUEUE_MIXED_REAL_LMS') == '1'
depth_rows = os.environ.get('YENEY_QUEUE_DEPTH_REAL_LMS') == '1'
packed_rows = os.environ.get('YENEY_QUEUE_PACKED_REAL_LMS')
cover_rows = os.environ.get('YENEY_QUEUE_COVER_REAL_LMS')
nav_media = os.environ.get('YENEY_NAV_MEDIA', '')
fullq_codec = os.environ.get('YENEY_FULLQ_CODEC', 'flac') if os.environ.get('YENEY_FULLQ') == '1' else 'flac'
assert fullq_codec in ('flac', 'alac', 'wav', 'converted-flac')
scale_mb = int(os.environ.get('YENEY_FULLQ_SCALE_MB', '0'))
assert scale_mb in (0, 4, 16, 40)
assert not scale_mb or os.environ.get('YENEY_FULLQ_EXPERIMENT') == 'scale'
playqueue_case = os.environ.get('YENEY_PLAYQUEUE_CASE')
fixture_count = 20 if playqueue_case else 4 if scale_mb else 12 if os.environ.get('YENEY_FULLQ') == '1' else 8
rates = (48000,) * fixture_count if packed_rows == 'pressure' else (
    (44100,) * fixture_count if nav_media or scale_mb else (44100, 48000) * (fixture_count // 2))
if cover_rows:
    from queue_cover_real_lms import make_cover
    make_cover(base/'cover.png')
for i,rate in enumerate(rates):
    path=base/f'input-{i}.wav'
    seconds = 360 if os.environ.get('YENEY_WS_LIFECYCLE') == '1' and i < 2 else 180 if (os.environ.get('YENEY_TIMING_03') == '1' or os.environ.get('YENEY_TIMING_03D') == '1') and i < 2 else 61 if nav_media else 90 if os.environ.get('YENEY_NAV_CASE') in ('S4b', 'S4c', 'S4d') else 24
    if os.environ.get('YENEY_WORK_DRIVEN_ROOM') == 'producing' and i in (0, 1, 3, 5):
        seconds = 180
    if packed_rows:
        seconds = 300 if packed_rows == 'benchmark' and i < 3 else 6 if packed_rows == 'pressure' else 8
    if depth_rows:
        seconds = 4
    if study_pacing and i < 4:
        seconds = (48, 48, 30, 30)[i]
    if os.environ.get('YENEY_SEEK_RESTART_TIMING') == '1' and i < 2:
        if i or os.environ.get('YENEY_NAV_CASE') != 'R-natural':
            seconds = 100
    if os.environ.get('YENEY_TIMING_03E_STEADY') and i < 2:
        seconds = 180
    if playqueue_case and i == 0:
        seconds = 105
    if scale_mb:
        seconds = (scale_mb*1000000 + rate*4-1)//(rate*4)
    source=bytearray(wav(rate,seconds,noise=True))
    if os.environ.get('YENEY_PLAY_MODE_CASE') or playqueue_case or study_pacing or mixed_rows or packed_rows or os.environ.get('YENEY_REAL_LMS_NAV_INVARIANTS')=='1' or os.environ.get('YENEY_FULLQ')=='1':
        # Distinct PCM makes a same-rate wrong-track binding observable.
        np.frombuffer(source,dtype=np.uint8,offset=44)[:] ^= np.uint8(((i+1)*17) % 256)
    if (depth_rows and i == 1) or packed_rows in ('benchmark', 'pressure'):
        packed = bytearray(len(source[44:]) * 3 // 2)
        packed[::3] = bytes([17]) * (len(packed) // 3)
        packed[1::3], packed[2::3] = source[44::2], source[45::2]
        source = bytearray(source[:44]) + packed
        struct.pack_into('<I', source, 4, len(source) - 8)
        struct.pack_into('<IHH', source, 28, rate * 6, 6, 24)
        struct.pack_into('<I', source, 40, len(packed))
    path.write_bytes(source)
    depth_tags = ['-T', 'REPLAYGAIN_TRACK_GAIN=-4.40 dB', '-T', 'REPLAYGAIN_TRACK_PEAK=1.000000'] if depth_rows and i == 2 else []
    picture = ['--picture='+str(base/'cover.png')] if cover_rows and i < 4 else []
    subprocess.run(['flac', *depth_tags,*picture,'-s','-f','-T',f'TITLE=Title & {i}','-T','ARTIST=Artist <one>',
                    '-T', 'ALBUM=Other album' if (playqueue_case and i == 19 or cover_rows and i >= 4) else 'ALBUM=Album & fixture',
                    '-T',f'TRACKNUMBER={i+1}', '-o',str(base/f'library/{i}.flac'),str(path)],check=True)
if fullq_codec in ('alac', 'wav', 'converted-flac'):
    for i in range(fixture_count):
        source = base / f'input-{i}.wav'
        if fullq_codec == 'converted-flac':
            subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', str(source), '-ar', '96000',
                            '-c:a', 'flac', '-metadata', f'title=Title & {i}',
                            '-metadata', 'artist=Artist <one>', '-metadata', 'album=Album & fixture',
                            str(base / f'library/fullq-{i}.flac')], check=True)
        elif fullq_codec == 'alac':
            subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', str(source), '-c:a', 'alac',
                            '-metadata', f'title=Title & {i}', '-metadata', 'artist=Artist <one>',
                            '-metadata', 'album=Album & fixture',
                            *(['-movflags', '+faststart'] if os.environ.get('YENEY_FULLQ_FASTSTART') == '1' else []),
                            str(base / f'library/fullq-{i}.m4a')], check=True)
        else:
            info = b'INFO'
            for tag, value in ((b'INAM', f'Title & {i}'), (b'IART', 'Artist <one>'), (b'IPRD', 'Album & fixture')):
                value = value.encode() + b'\0'
                info += tag + struct.pack('<I', len(value)) + value + (b'\0' if len(value) % 2 else b'')
            data = bytearray(source.read_bytes() + b'LIST' + struct.pack('<I', len(info)) + info)
            data[4:8] = struct.pack('<I', len(data) - 8)
            (base / f'library/fullq-{i}.wav').write_bytes(data)
if nav_media:
    from alac_seek_fixtures import encode
    for i in range(8):
        if i == 0 and nav_media.startswith('private-'):
            name = '01 Mira.m4a' if nav_media == 'private-mira' else '04 I Put A Spell On You.m4a'
            original = Path(os.environ['YENEY_LENGTH_FIXTURE_DIR']) / name
            assert original.is_file(), original
            (base/f'library/nav-{i}.m4a').symlink_to(original)
        else:
            source = base/f'input-{i}.wav'
            if (i == 0 or nav_media == 'converted-album' or i == 1 and nav_media.endswith('mixed')) and nav_media.startswith('converted'):
                source_rate = 192000 if nav_media.endswith('192000') or i == 1 else 96000
                source = base/f'converted-{i}-{source_rate}.wav'
                source.write_bytes(hires_wave(hires_pcm(source_rate, 61), source_rate))
            if nav_media == 'flac':
                subprocess.run(['flac', '-s', '-f', '-T', f'TITLE=Title & {i}',
                                '-T', 'ARTIST=Artist <one>', '-T', 'ALBUM=Album & fixture',
                                '-o', str(base/f'library/nav-{i}.flac'), str(source)], check=True)
            elif i == 0 and nav_media.startswith('converted-flac'):
                subprocess.run(['flac','-s','-f','--force-raw-format','--endian=little','--sign=signed',
                                '--channels=2','--bps=24',f'--sample-rate={source_rate}',
                                '-T',f'TITLE=Title & {i}','-T','ARTIST=Artist <one>',
                                '-T','ALBUM=Album & fixture',*(['--blocksize=4609'] if 'nonaligned' in nav_media else []),
                                '-o',str(base/f'library/nav-{i}.flac'),'-'],input=source.read_bytes()[44:],check=True)
            else:
                encode(source, base/f'library/nav-{i}.m4a', i, trim=nav_media == 'trim',
                       bits=24 if (i == 0 or nav_media == 'converted-album' or i == 1 and nav_media.endswith('mixed')) and nav_media.startswith('converted') else 16)
for i,rate in ((4,44100),(5,48000)):
    cookie,packets=alac_parts(alac(24))
    cookie=cookie[:20]+struct.pack('!I',rate)
    count=(24*rate+4095)//4096
    (base/f'library/{i}.m4a').write_bytes(mp4(cookie,[packets[0]]*count,count*4096))
for rate in (88200,96000):
    path=base/f'hires-{rate}.wav';path.write_bytes(wav(rate,24,noise=True))
    subprocess.run([str(LMS_HOME/'Bin/x86_64-linux/sox'),str(path),'-b','24',str(base/f'library/hires-{rate}.flac')],check=True)
unknown=bytearray((base/'library/hires-96000.flac').read_bytes())
unknown[21]&=0xf0;unknown[22:26]=bytes(4)
(base/'library/unknown-96000.flac').write_bytes(unknown)
native_sources={}
for kind in ('flac','alac'):
    for rate in (88200,96000):
        parts=[]
        for track in range(4):
            samples=hires_pcm(rate,4,start=track*rate*4)
            parts.append(samples)
            extension='flac' if kind=='flac' else 'm4a'
            name=f'native-{kind}-{rate}-{track}.{extension}'
            path=base/'library'/name
            if kind=='flac':
                source=base/(name+'.wav');source.write_bytes(hires_wave(samples,rate))
                subprocess.run(['flac','-s','-f','-T',f'TITLE=Native {track}','-T',f'ALBUM=Native {kind} {rate}',
                                '-T',f'TRACKNUMBER={track+1}','-o',str(path),str(source)],check=True)
            else:path.write_bytes(hires_alac(samples,rate))
        native_sources[kind,rate]=np.concatenate(parts)
# Own fixtures only: no private owner files enter the LMS library.
for rate in (44100,88200,96000):
    parts=[]
    for track in range(4):
        samples=hires_pcm(rate,4,start=track*rate*4);parts.append(samples)
        if track in (0,1):
            stored=np.concatenate((np.zeros((113,2),dtype=np.int32),samples,np.zeros((219,2),dtype=np.int32)))
            options=dict(trim=(113,len(samples))) if track==0 else dict(smpb=(113,219,len(samples)))
        else:
            stored=samples
            capacity=((len(samples)+4095)//4096+(1 if track==3 else 0))*4096
            options=dict(smpb=(0,capacity-len(samples),len(samples)))
            if track==3:options.update(zero_tail=True,declared=capacity)
        (base/'library'/f'native-lengthalac-{rate}-{track}.m4a').write_bytes(length_alac(stored,rate,**options))
    native_sources['lengthalac',rate]=np.concatenate(parts)
(base/'prefs/server.prefs').write_text('---\naudiodir: '+str(base/'library')+'\nplaylistdir: '+str(base/'playlists')+'\ncheckVersion: 0\nlanguage: EN\n')
# Seed CLI preferences so first-start plugin migration cannot replace the port.
(base/'prefs/plugin/cli.prefs').write_text('---\ncliport: 19090\n_version: 1\n')
if os.environ.get('YENEY_REAL_LMS_PODCAST_ONLY')=='1':
    (base/'prefs/plugin/state.prefs').write_text('---\nPodcast: enabled\n_version: 1\n')
if nav_media or fullq_codec == 'alac':
    # This variant contains only ALAC M4A files. Keep URL-suffix lookups from
    # replacing the scanned codec with generic MP4 during a later seek.
    native_config = base/'cache/InstalledPlugins/Plugins/SeekAlac'
    native_config.mkdir(parents=True)
    (native_config/'install.xml').write_text('<extension><id>yeney-seek-alac-fixtures</id><name>ALAC seek fixtures</name><version>1.0</version><defaultState>enabled</defaultState><targetApplication><id>Lyrion Music Server</id><minVersion>9.1.1</minVersion><maxVersion>*</maxVersion></targetApplication></extension>')
    (native_config/'custom-types.conf').write_text('alc m4a,mp4,m4b audio/x-m4a-lossless audio\n')
    (native_config/'custom-convert.conf').write_text('proxy alcx alc\nproxy mp4 alc\nalcx alc * *\n\t-\nmp4 alc * *\n\t-\n')
    with (base/'prefs/server.prefs').open('a') as prefs:
        prefs.write('prioritizeNative: 1\ndisabledformats:\n')
        for source in ('alc', 'alcx', 'mp4'):
            for output in ('flc', 'pcm', 'mp3', 'aac'):
                prefs.write(f'  - {source}-{output}-*-*\n')
# Add the generated seek fixture before the LMS scan and codec selection.
if os.environ.get('YENEY_FULL_ROW'):
    from full_row_test import prepare
    prepare(base, os.environ['YENEY_FULL_ROW'])
lms=bridge=tap=sonos=remote=proxy=None
identity_only=os.environ.get('YENEY_REAL_LMS_IDENTITY_ONLY')=='1'
name_only=os.environ.get('YENEY_REAL_LMS_NAME_ONLY')=='1'
volume_only=os.environ.get('YENEY_REAL_LMS_VOLUME_ONLY')=='1'
extra_remotes=[]
lms_log=(base/'lms.log').open('w');bridge_log=(base/'bridge.log').open('w')
try:
    lms_source = LMS_HOME
    if playqueue_case in ('half-built', 'unconfirmed'):
        from playqueue_real_lms import instrument_lms
        lms_source = instrument_lms(LMS_HOME, base / 'instrumented-lms')
        perl_env['YENEY_PLAYQUEUE_STAGE'] = str(base / 'half-built.status')
    command=['perl',str(lms_source/'slimserver.pl'),'--prefsdir',str(base/'prefs'),'--cachedir',str(base/'cache'),
             '--logdir',str(base/'log'),'--httpport','9000','--httpaddr','127.0.0.1','--cliport','19090',
             '--cliaddr','127.0.0.1','--playeraddr','127.0.0.1','--streamaddr','127.0.0.1',
             '--advertiseaddr','127.0.0.1','--norestart']
    if nav_media: command += ['--debug=player.source=DEBUG']
    if os.environ.get('YENEY_REAL_LMS_PODCAST_ONLY')=='1':command += ['--debug=formats.xml=DEBUG','--debug=plugin.podcast=DEBUG']
    lms=subprocess.Popen(command,stdout=lms_log,stderr=subprocess.STDOUT,start_new_session=True,env=perl_env)
    def available():
        if lms.poll() is not None:raise AssertionError('real LMS exited: '+(base/'lms.log').read_text())
        try:return cli('version ?')[-1]=='9.1.1'
        except OSError:return False
    wait(available,30,'LMS startup')
    print('REAL LMS version: '+cli('version ?')[-1],flush=True)
    proxy=CLIProxy()
    cli('rescan')
    wait(lambda:cli('rescan ?')[-1]=='0' and int(cli('info total songs ?')[-1])>=8,90,'library scan')
    rows=cli('songs 0 100 tags:u');tracks=[]
    for field in rows:
        key,sep,value=field.partition(':')
        if key=='id':tracks.append({'id':value})
        elif tracks and sep:tracks[-1][key]=value
    tracks.sort(key=lambda t:t.get('url',''))
    (base/'library.json').write_text(json.dumps(tracks,indent=2))
    ids=[t['id'] for t in tracks if t.get('url','').rsplit('/',1)[-1] in ('0.flac','1.flac','2.flac','3.flac')]
    window_ids=[t['id'] for t in tracks if t.get('url','').rsplit('/',1)[-1] in tuple(f'{i}.flac' for i in range(fixture_count))]
    if playqueue_case:
        window_ids = [next(t['id'] for t in tracks if t.get('url', '').endswith(f'/{i}.flac'))
                      for i in range(fixture_count)]
    alac_ids=[t['id'] for t in tracks if t.get('url','').rsplit('/',1)[-1] in ('4.m4a','5.m4a')]
    assert len(ids)==4 and len(alac_ids)==2,tracks
    if nav_media:
        window_ids = [next(t['id'] for t in tracks if t.get('url','').endswith(f'/nav-{i}.flac' if nav_media == 'flac' or i == 0 and nav_media.startswith('converted-flac') else f'/nav-{i}.m4a')) for i in range(8)]
    if fullq_codec in ('alac', 'wav', 'converted-flac'):
        extension = 'm4a' if fullq_codec == 'alac' else 'flac' if fullq_codec == 'converted-flac' else 'wav'
        window_ids = [next(t['id'] for t in tracks if t.get('url', '').endswith(f'/fullq-{i}.{extension}'))
                      for i in range(fixture_count)]
    assert len(window_ids)==fixture_count,tracks
    if identity_only:
        from lms_identity_test import IdentitySpeaker, captured_rooms
        sonos=Coordinator(('127.0.0.1',1400),IdentitySpeaker)
        sonos.product='Play:1'
        sonos.firmware=captured_rooms()['Study']
    else:
        sonos=Coordinator(('127.0.0.1',1400),Device)
    sonos.follow_controls=True;sonos.consume_stream=True
    sonos.require_backup=True
    sonos.volume=20;sonos.muted=0
    sonos.expected_title_prefix='';sonos.expected_albums=['Album & fixture','No Album','',None,'Audiophile Recordings volume 3','The Absence']+[f'Native {k} {r}' for k in ('flac','alac') for r in (88200,96000)]
    if playqueue_case or cover_rows:
        sonos.expected_albums.append('Other album')
    if not direct_slimproto:
        tap=Tap()
    env=dict(os.environ,YENEY_QUEUE_BACKUP='1',YENEY_LMS_VOLUME='off',YENEY_VOLUME_MAX='100',YENEY_PLAYBACK_MODE='queue',YENEY_STREAM_PACING='sonos',YENEY_START_LEAD_MS='1000',YENEY_TIMING_PROBE='1',YENEY_POLL='events',YENEY_QUEUE_DISK_MIB=os.environ.get('YENEY_FULLQ_QUOTA_MIB', '256' if nav_media else '64'),STATE_DIRECTORY=str(base))
    if os.environ.get('YENEY_REAL_LMS_PODCAST_ONLY') == '1':
        # The podcast renderer consumes some episodes at 5× real play speed.
        # Its accelerated playback clock cannot use a real-time byte budget.
        env['YENEY_QUEUE_PACING'] = 'off'
        # These fixture assertions exercise upper-bound WAV framing and EOF.
        env['YENEY_QUEUE_FORMAT'] = 'wav'
    if os.environ.get('YENEY_REAL_LMS_NAV_INVARIANTS')=='1':env['YENEY_LMS_ICON']=''
    if volume_only:env['YENEY_LMS_VOLUME']='speaker'
    # Shortened-row contracts need a format that still produces a suffix.
    # S3-fixed repeats the same held FLAC input on its original fixed wire.
    nav_case = os.environ.get('YENEY_NAV_CASE', '')
    if nav_case.startswith('R-') or nav_case in ('S3', 'B1', 'B2', 'F3'):
        env['YENEY_QUEUE_FORMAT'] = 'wav'
    env.update(bridge_environment)
    bridge_prefix = ['stdbuf', '-oL'] if exact_position_scenario or radio_only else []
    bridge=subprocess.Popen([*bridge_prefix, os.environ.get('YENEY_ACCEPTANCE_BINARY',str(ROOT/'yeney')),'--room=Study','--ip=127.0.0.1',f'--server=127.0.0.1:{tap.port if tap else 3483}'],
                            stdout=bridge_log,stderr=subprocess.STDOUT,env=env,start_new_session=True)
    if direct_slimproto:
        def direct_identity():
            return [field[9:] for field in cli('players 0 10') if field.startswith('playerid:')]
        wait(direct_identity, 10, 'direct player registration')
        mac, = direct_identity()
        wait(lambda: cli('connected ?', mac)[-1] == '1', 10, 'direct player connected')
    else:
        wait(lambda:any(r['op']=='HELO' for r in tap.records),10,'HELO')
        hello=next(r for r in tap.records if r['op']=='HELO')
        assert b'MaxSampleRate=192000' in bytes.fromhex(hello['body']),hello
        print('PASS queue HELO MaxSampleRate=192000; ordinary stream remains 48000',flush=True)
        mac=':'.join(f'{v:02x}' for v in bytes.fromhex(hello['body'])[2:8])
        wait(lambda:cli('connected ?',mac)[-1]=='1',10,'player connected')
        assert b'Model=yeney,' in bytes.fromhex(hello['body']) and b'HasDigitalOut=' not in bytes.fromhex(hello['body'])
    if nav_media:
        import sqlite3
        updated = 0
        for database in base.rglob('*.db'):
            with sqlite3.connect(database) as db:
                if db.execute("select name from sqlite_master where name='tracks'").fetchone():
                    for track_id in window_ids:
                        updated += db.execute("update tracks set replay_gain=-4.4, replay_peak=1, content_type=? where id=?", ('flc' if nav_media == 'flac' or track_id == window_ids[0] and nav_media.startswith('converted-flac') else 'alc', track_id)).rowcount
                    if nav_media.startswith('private-'):
                        db.execute('update tracks set title=? where id=?', ('Title & 0', window_ids[0]))
        assert updated == 8, updated
        print('ALAC disabled formats: ' + repr(cli('pref disabledformats ?')), flush=True)
        cli('pref prioritizeNative 1')
        cli('playerpref replayGainMode 1', mac)
        cli('playerpref transitionType 0', mac)
        source_kind = ('private-read-in-place 24/96000' if nav_media.startswith('private-') else
                       'generated 24/96000 FLAC + 24/192000 ALAC duration=61' if nav_media.endswith('mixed') else
                       f'generated 24/{192000 if nav_media.endswith("192000") else 96000} duration=61' if nav_media.startswith('converted') else
                       'generated 16/44100 duration=61')
        print(f'ALAC variant={nav_media} ReplayGain mode=1 track_gain=-4.4 source={source_kind}', flush=True)
    audio_page=urlopen('http://127.0.0.1:9000/settings/player/audio.html?player='+mac,timeout=10).read().decode()
    (base/'player-audio-settings.txt').write_text(audio_page)
    assert 'pref_digitalVolumeControl' not in audio_page, 'native volume preference unexpectedly offered'
    assert 'pref_transitionType' in audio_page, 'player audio settings did not render'
    print('PASS real LMS 9.1.1 native volume preference: Model=yeney; Settings > Player > Audio rendered; pref_digitalVolumeControl absent (HasDigitalOut defaults to 0); YeneY setting is sole source',flush=True)
    if identity_only:
        binary = os.environ.get('YENEY_ACCEPTANCE_BINARY', str(ROOT/'yeney'))
        fields = cli('players 0 100')
        print('IDENTITY CLI players: '+repr(fields), flush=True)
        print('IDENTITY CLI model: '+repr(cli('model ?',mac)), flush=True)
        print('IDENTITY CLI modelname: '+repr(cli('modelname ?',mac)), flush=True)
        expected = subprocess.check_output([binary, '--version'], text=True).strip()
        model='Sonos Play:1 (YeneY)'
        lms_firmware=expected[:-1]+'; Sonos 86.10; rows '+env.get('YENEY_QUEUE_FORMAT', 'flac')+')'
        assert 'model:yeney' in fields and 'modelname:'+model in fields, fields
        assert 'firmware:'+lms_firmware in fields, (lms_firmware, fields)
        state=base/('stream-pacing-'+b'Study'.hex()+'.json')
        wait(lambda:state.exists() and json.loads(state.read_text()).get('playback',{}).get('firmware')==expected, 5, 'firmware status')
        bridge_log.flush()
        assert 'yeney: version='+expected in (base/'bridge.log').read_text()
        hellos=[bytes.fromhex(r['body'])[36:].decode() for r in tap.records if r['op']=='HELO']
        assert any('Firmware='+lms_firmware in caps.split(',') and caps.startswith('Model=yeney,ModelName='+model+',') for caps in hellos),hellos
        print('PASS C6 real LMS 9.1.1: firmware='+lms_firmware+'; model=yeney modelname='+model+
              '; bridge version matches --version, journal and room status', flush=True)
        raise SystemExit(0)
    if name_only:
        wait(lambda:cli('name ?',mac)[-1]=='Study (Sonos)',10,'initial true name')
        cli('playlist clear',mac)
        cli('playlistcontrol cmd:add track_id:'+','.join(ids),mac)
        wait(lambda:cli('playlist tracks ?',mac)[-1]=='4',10,'four stopped playlist tracks')
        assert cli('mode ?',mac)[-1]=='stop', 'name regression must retain stopped state'
        cli('mixer volume 37',mac)
        prefs={'plugin.material-skin:icon':'{"icon":"owner-name-test"}', 'syncVolume':'0', 'syncPower':'0', 'transitionType':'0'}
        for key,value in prefs.items():cli('playerpref '+key+' '+quote(value,safe=''),mac)
        cli('playlist repeat 2',mac);cli('playlist shuffle 0',mac)
        def saved():
            return {key:cli('playerpref '+key+' ?',mac)[-1] for key in prefs} | {
                'volume':cli('mixer volume ?',mac)[-1], 'repeat':cli('playlist repeat ?',mac)[-1],
                'shuffle':cli('playlist shuffle ?',mac)[-1], 'playlist':cli('status - 100 tags:u',mac)[3:],
                'syncgroups':cli('syncgroups ?')}
        # Select only stable playlist fields; connection/name/timestamps are expected to change.
        def stable():
            value=saved();value['playlist']=[v for v in value['playlist'] if v.startswith(('playlist index:','id:','url:','playlist_tracks:','playlist_cur_index:','mode:'))]
            return value
        before=stable()
        for suffix,display in [('no','Study'),('yes','Study (Sonos)')]:
            stop(bridge);bridge=None
            wait(lambda:cli('connected ?',mac)[-1]=='0',10,'disconnect')
            mark=len(tap.records)
            env['YENEY_SHOW_SONOS_SUFFIX']=suffix
            bridge=subprocess.Popen([os.environ.get('YENEY_ACCEPTANCE_BINARY',str(ROOT/'yeney')),'--room=Study','--ip=127.0.0.1',f'--server=127.0.0.1:{tap.port}'],stdout=bridge_log,stderr=subprocess.STDOUT,env=env,start_new_session=True)
            wait(lambda:cli('connected ?',mac)[-1]=='1' and cli('name ?',mac)[-1]==display,15,'configured display '+display)
            wait(lambda:any(r['op']=='SETD' for r in tap.records[mark:]),10,'SETD display exchange')
            names=[bytes.fromhex(r['body'])[1:].rstrip(b'\0').decode() for r in tap.records[mark:] if r['op']=='SETD' and bytes.fromhex(r['body'])[:1]==b'\0']
            assert display in names,names
            assert stable()==before,(stable(),before)
            state=base/('stream-pacing-'+b'Study'.hex()+'.json')
            wait(lambda:state.exists() and json.loads(state.read_text()).get('display_name')==display,5,'identity snapshot')
            status=json.loads(state.read_text())
            assert status['true_name']=='Study (Sonos)' and status['mac']==mac,status
            print('PASS real LMS 9.1.1 suffix='+suffix+' name='+display+' MAC='+mac+' SETD verified; Material icon, sync preferences/groups, volume and four-track stopped playlist state unchanged',flush=True)
            # Let registration's name/pref echoes finish before simulating an
            # administrator rename; an in-flight startup echo can overwrite it.
            wait(lambda:time.monotonic()-max(r['when'] for r in tap.records[mark:] if r['op']=='SETD')>.3,5,'name registration settled')
            cli('name Web%20rename',mac)
            wait(lambda:cli('name ?',mac)[-1]=='Web rename',5,'web rename equivalent name command')
            assert json.loads(state.read_text())['true_name']=='Study (Sonos)'
        stop(bridge);bridge=None
        env['YENEY_SHOW_SONOS_SUFFIX']='yes'
        bridge=subprocess.Popen([os.environ.get('YENEY_ACCEPTANCE_BINARY',str(ROOT/'yeney')),'--room=Study','--ip=127.0.0.1',f'--server=127.0.0.1:{tap.port}'],stdout=bridge_log,stderr=subprocess.STDOUT,env=env,start_new_session=True)
        wait(lambda:cli('name ?',mac)[-1]=='Study (Sonos)',15,'restart overrides web rename')
        print('PASS LMS name mutation lasts until next YeneY restart; configured display reapplied through SETD, without CLI rename for toggle',flush=True)
        raise SystemExit(0)
    if volume_only:
        from volume_test import notify
        from types import SimpleNamespace
        wait(lambda:getattr(sonos,'volume',None)==int(float(cli('mixer volume ?',mac)[-1])),10,'initial volume')
        for value in (0,25,50,100):
            cli('mixer volume '+str(value),mac)
            wait(lambda:getattr(sonos,'volume',None)==value,5,'exact speaker volume '+str(value))
            assert int(float(cli('mixer volume ?',mac)[-1]))==value
        cli('mixer muting 1',mac)
        wait(lambda:getattr(sonos,'muted',0)==1,5,'speaker mute')
        n=len(sonos.volume_writes)
        sonos.volume=42;sonos.muted=0
        notify(SimpleNamespace(sonos=sonos,until=lambda f:wait(f,5,'volume subscription')))
        wait(lambda:int(float(cli('mixer volume ?',mac)[-1]))==42 and cli('mixer muting ?',mac)[-1]=='0',5,'app volume/mute in real LMS')
        time.sleep(.5)
        assert len(sonos.volume_writes)==n,'speaker echo'
        mutations=[r['request'] for r in proxy.records if ' mixer ' in r['request'] and not r['request'].endswith(' ?')]
        assert mutations==[mac+' mixer muting 0',mac+' mixer volume 42'],mutations
        print('PASS real LMS 9.1.1 exact mixer source: 0/25/50/100 and mute -> exact speaker values; app volume 42/mute 0 -> LMS once, raw MAC, no echo; audg gains never used',flush=True)
        raise SystemExit(0)
    def packets(event):return [r for r in tap.records if r.get('event')==event]
    def items():
        with sonos.lock:return [i for i in sonos.items if 'resource' in i]
    def select_item(index):
        wait(lambda:len(items())>index,15,'prepared speaker item')
        item=items()[index]
        with sonos.lock:
            sonos.position=dict(Track=str(sonos.items.index(item)+1),TrackURI=item['uri'],RelTime='00:00:00')
            sonos.transport_state='PLAYING'
    def identity(index):
        wait(lambda:int(cli('playlist index ?',mac)[-1])==index,3,'LMS/audible index')
        assert not tap.errors,tap.errors
        text=(base/'bridge.log').read_text()
        assert 'rearm-loop room=' not in text and 'state=drain' not in text,text[-8000:]
        assert all('reason=speaker-' in line for line in text.splitlines() if 'queue LMS mutation ' in line),text[-8000:]
    if radio_only:
        from radio_real_lms import run
        run(globals())
        raise SystemExit(0)
    if cover_rows:
        from queue_cover_real_lms import run
        run(globals(), cover_rows)
        raise SystemExit(0)
    if os.environ.get('YENEY_REAL_LMS_PODCAST_ONLY')=='1':
        from podcast_real_lms import run
        run(globals())
        raise SystemExit(0)
    if playqueue_case:
        from playqueue_real_lms import run
        run(globals(), playqueue_case)
        raise SystemExit(0)
    if os.environ.get('YENEY_ROOM_TRANSITION_CASE'):
        from websocket_room_lifecycle import run_transition
        run_transition(globals(), os.environ['YENEY_ROOM_TRANSITION_CASE'])
        raise SystemExit(0)
    # Check queue policy against the real LMS shuffle order.
    if os.environ.get('YENEY_PLAY_MODE_CASE'):
        from play_mode_real_lms import run
        run(globals(), os.environ['YENEY_PLAY_MODE_CASE'])
        raise SystemExit(0)
    # Intercept individual transport replies on the loopback renderer.
    if os.environ.get("YENEY_TRANSPORT_CASE"):
        from transport_reply_real_lms import run
        run(globals(), os.environ["YENEY_TRANSPORT_CASE"])
        raise SystemExit(0)
    # Exercise lost queue replies with the real LMS and CLI recorder.
    if os.environ.get('YENEY_EDIT_CASE'):
        from edit_reply_real_lms import run
        run(globals(), os.environ['YENEY_EDIT_CASE'])
        raise SystemExit(0)
    if os.environ.get('YENEY_REACH_CASE'):
        from reach_real_lms import run
        run(globals(), os.environ['YENEY_REACH_CASE'])
        raise SystemExit(0)
    if os.environ.get('YENEY_TIMING_03E_CHANGE'):
        from timing_room_real_lms import run_change
        run_change(globals(), os.environ['YENEY_TIMING_03E_CHANGE'])
        raise SystemExit(0)
    if os.environ.get('YENEY_TIMING_03E_SUBSCRIPTION'):
        from timing_room_real_lms import run_subscription
        run_subscription(globals(), os.environ['YENEY_TIMING_03E_SUBSCRIPTION'])
        raise SystemExit(0)
    if os.environ.get('YENEY_TIMING_03E_STEADY'):
        from timing_room_real_lms import run_steady
        run_steady(globals(), os.environ['YENEY_TIMING_03E_STEADY'])
        raise SystemExit(0)
    if os.environ.get('YENEY_WS_LIFECYCLE') == '1':
        from websocket_room_lifecycle import run
        run(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_TIMING_03D_CONTRACT') == '1':
        from speaker_contract_real_lms import run
        run(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_TIMING_03D') == '1':
        from speaker_events_real_lms import run
        run(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_TIMING_03') == '1':
        from speaker_position_real_lms import run
        run(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_FULLQ_EXPERIMENT'):
        from full_queue_experiments import run
        run(locals())
        raise SystemExit(0)
    if os.environ.get('YENEY_FULLQ')=='1':
        from full_queue_real_lms import run
        run(locals())
        raise SystemExit(0)
    if exact_position_scenario:
        exact_position_scenario(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_REAL_LMS_NAV_INVARIANTS')=='1':
        from navigation_invariants_real_lms import run
        run(globals())
        if os.environ.get('YENEY_FULLQ_Q8') == '1':
            swaps = [line for line in (base/'bridge.log').read_text().splitlines() if 'window replace ' in line]
            replacements = sum('reason=seek-partial edits=2' in line for line in swaps)
            assert len(swaps) == replacements, ('Q8 unexpected replacements', swaps)
            print(f'Q8 seek_partial_replacements={replacements} expected=2', flush=True)
            assert replacements == 2, ('Q8 full to suffix to frame-zero history', replacements)
        raise SystemExit(0)
    if depth_rows:
        from queue_depth_real_lms import run
        run(globals())
        raise SystemExit(0)
    if role := os.environ.get('YENEY_WORK_DRIVEN_ROOM'):
        from work_driven_rooms import room
        room(globals(), role)
        raise SystemExit(0)
    if packed_rows:
        from queue_packed_real_lms import run
        run(globals())
        raise SystemExit(0)
    if mixed_rows:
        from queue_mixed_real_lms import run
        run(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_REAL_LMS_NAV_ONLY')=='1':
        from navigation_real_lms import run
        run(globals())
        raise SystemExit(0)
    if os.environ.get('YENEY_REAL_LMS_LAZY_ONLY')=='1':
        from lazy_real_lms import run
        run(globals())
        raise SystemExit(0)
    if study_pacing:
        from queue_pacing_study_test import run
        run(globals(), study_pacing)
        raise SystemExit(0)
    hires_only=os.environ.get('YENEY_REAL_LMS_HIRES_ONLY')=='1'
    if not hires_only:
        cli('playlistcontrol cmd:load track_id:'+','.join(window_ids),mac)
        wait(lambda:len(items())>=1,15,'initial takeover')
        select_item(0);wait(lambda:len(packets('STMs'))>=1)
        identity(0)
        wait(lambda:len(items())==len(window_ids),3,'complete playlist mirror')
        assert len(sonos.actions('Play'))==1,sonos.calls
        controls_only=os.environ.get('YENEY_REAL_LMS_CONTROLS_ONLY')=='1'
        for index in (() if controls_only else range(1,8)):
            # Keep the fake's RelTime continuous until the natural boundary.
            for second in range(1,24):
                time.sleep(1)
                with sonos.lock:sonos.position['RelTime']=f'00:00:{second:02}'
            select_item(index);wait(lambda:len(packets('STMs'))>=index+1)
            identity(index)
            wait(lambda:len(items())==len(window_ids),3,'complete natural static mirror')
            if index>=3:
                assert len(items()) == len(window_ids)
                assert 'reason=history-limit' not in (base/'bridge.log').read_text()
        if not controls_only:
            assert len(sonos.actions('Play'))==1 and len(items())==len(window_ids)
            assert (base/'bridge.log').read_text().count('ownership acquired')==1
        if not controls_only: print('PASS real LMS 9.1.1 eight-entry album: eight local FLAC tracks, 44.1/48 kHz, seven audible joins, eight static rows, matching LMS index, no CLI mutation/rearm/restart',flush=True)
        for index in ((1,0) if controls_only else (2,3)):
            before=len(packets('STMs'));cli(f'playlist index {index}',mac)
            wait(lambda:len(packets('STMs'))>before,15,'LMS next/previous acknowledgement')
            identity(index)
        # Static history can retain the entire target. Start a fresh, gated
        # producer so this existing controls case still exercises a seek
        # beyond its produced prefix rather than a covered in-item seek.
        cli('stop',mac);wait(lambda:not items(),10,'controls prefix setup release')
        from navigation_http_gate import NavigationHTTPGate
        controls_gate=NavigationHTTPGate(hold_request=1)
        tap.http_gate=controls_gate
        cli('playlist clear',mac)
        cli('playlistcontrol cmd:add track_id:'+','.join(window_ids),mac)
        before=len(packets('STMs'))
        control_index=0 if controls_only else 3
        cli(f'playlist index {control_index}',mac);cli('play',mac)
        wait(lambda:len(items())==len(window_ids),10,'controls fresh static mirror')
        select_item(control_index)
        wait(lambda:len(packets('STMs'))>before,10,'controls fresh producer audible')
        wait(tap.http_gate.held.is_set,5,'controls producer held before seek point')
        cli('pause 1',mac);wait(lambda:sonos.transport_state=='PAUSED_PLAYBACK')
        time.sleep(10);cli('play',mac);wait(lambda:sonos.transport_state=='PLAYING')
        before=len(packets('STMs'))
        cli('time 12',mac);wait(lambda:any(a[1].get('Unit')=='TRACK_NR' for a in sonos.actions('Seek')),10,'seek')
        wait(lambda:len(packets('STMs'))>before and sonos.transport_state=='PLAYING',10,'seek confirmed start')
        # A relay seek is a newly rendered remaining source, never REL_TIME on
        # the previous asset. Its duration proves LMS applied the source offset.
        with sonos.lock: current_uri=sonos.position['TrackURI']
        duration=next(item for item in items() if item['uri']==current_uri)['resource']['duration']
        seconds=sum(int(v)*factor for v,factor in zip(duration.split(':'),(3600,60,1)))
        assert 10<=seconds<=15,('seek remaining duration',duration)
        wait(lambda:9<=float(cli('time ?',mac)[-1])<=14,3,'LMS seek source offset')
        assert not any(a[1].get('Unit')=='REL_TIME' for a in sonos.actions('Seek'))
        cli('playlist move 1 2',mac)
        cli('playlistcontrol cmd:add track_id:'+ids[0],mac)
        cli('playlist delete 4',mac)
        time.sleep(1.2)
        assert 'relay fault=queue flushed' not in (base/'bridge.log').read_text(),'LMS cancellation reported as renderer failure'
        identity(0 if controls_only else 3)
        stops=len(sonos.actions('Stop'))
        cli('stop',mac);wait(lambda:sonos.transport_state=='STOPPED' and len(sonos.actions('Stop'))>stops)
        wait(lambda:cli('mode ?',mac)[-1]=='stop',3,'explicit stop')
        time.sleep(.2)
        before=len(packets('STMs'));plays=len(sonos.actions('Play'));cli('play',mac)
        wait(lambda:len(packets('STMs'))>before and len(sonos.actions('Play'))==plays+1,15,'stop/new play')
        identity(0 if controls_only else 3)
        print('PASS real LMS controls: next/previous, pause/resume, seek, playlist edit, stop/new play; one Play per start, no mutation echo',flush=True)
        tap.http_gate = None
        controls_gate.close()
        time.sleep(3.2)
        resume_plays=len(sonos.actions('Play'));resume_adds=len(sonos.actions('AddURIToQueue'))
        with sonos.lock:sonos.transport_state='PAUSED_PLAYBACK'
        wait(lambda:cli('mode ?',mac)[-1]=='pause',3,'external pause in LMS')
        wait(lambda:any(r['request']==mac+' pause 1' for r in proxy.records),3,'speaker pause mutation')
        resume_at=time.monotonic()
        with sonos.lock:sonos.transport_state='PLAYING'
        wait(lambda:cli('mode ?',mac)[-1]=='play',3,'external resume in LMS')
        wait(lambda:any(r['request']==mac+' pause 0' for r in proxy.records),3,'speaker resume mutation')
        time.sleep(.3)
        if any(r.get('command')=='q' and r['when']>=resume_at for r in tap.records):
            wait(lambda:'resume echo adopted' in (base/'bridge.log').read_text(),3,'cached resume echo adoption')
        assert len(sonos.actions('Play'))==resume_plays and len(sonos.actions('AddURIToQueue'))==resume_adds,'external resume restarted renderer'
        identity(0 if controls_only else 3)
        with sonos.lock:
            sonos.transport_state='STOPPED';sonos.position.update(TrackURI='',RelTime='00:00:00')
        wait(lambda:cli('mode ?',mac)[-1]=='stop' and not items(),3,'external stop/release in LMS')
        wait(lambda:any(r['request']==mac+' stop' for r in proxy.records),3,'speaker stop mutation')
        print('PASS real LMS speaker actions: pause 1 / pause 0 / stop once, each verified within 3 s, owned release, no echo loop',flush=True)
        cli('stop',mac)
        for position,rate in enumerate((44100,48000)):
            cli('playlistcontrol cmd:load track_id:'+alac_ids[position],mac)
            wait(lambda:any(i['metadata'].get('title','').split(' - ')[-1]==str(4+position)
                            and i['resource'].get('sampleFrequency')==str(rate) for i in items()),15,'ALAC prepared')
            assert sum(r['op']=='HELO' for r in tap.records)==1,tap.records
            identity(0)
            wait(lambda:packets('STMd') and packets('STMd')[-1]['when']>=packets('STMs')[-1]['when'],10,'ALAC fully produced')
            cli('stop',mac)
        print('PASS real LMS ALAC sources: generated MP4 at 44.1/48 kHz, finite queue starts, one connection HELO',flush=True)
        for source_rate,target_rate in ((88200,44100),(96000,48000)):
            track=next(t for t in tracks if t.get('url','').endswith(f'hires-{source_rate}.flac'))
            starts=len(packets('STMs'));cli('playlistcontrol cmd:load track_id:'+track['id'],mac)
            wait(lambda:len(packets('STMs'))>starts,20,'high-rate resampled start')
            resource=items()[0]['resource']
            assert resource['sampleFrequency']==str(target_rate) and resource['bitsPerSample']=='24',resource
            assert f'decimation source={source_rate} target={target_rate}' in (base/'bridge.log').read_text()
            print(f'PASS real LMS core decimation: native {source_rate} Hz -> {target_rate} Hz, 24-bit, PLAYING',flush=True)
            cli('stop',mac)
    for (kind,rate),source_pcm in native_sources.items():
        selected=[t for t in tracks if f'native-{kind}-{rate}-' in t['url']]
        assert len(selected)==4,selected
        cli('stop',mac)
        adds_before=len(sonos.actions('AddURIToQueue'));issued=time.monotonic()
        cli('playlistcontrol cmd:load track_id:'+','.join(t['id'] for t in selected),mac)
        start_count=len(packets('STMs'))
        wait(lambda:len(sonos.actions('AddURIToQueue'))>adds_before and items() and items()[0]['metadata']['album']==(f'Native {kind} {rate}' if kind=='flac' else 'No Album'),3,'native first exact publication')
        first_add=sonos.actions('AddURIToQueue')[-1][3]
        request=next(r for r in tap.records if r.get('command')=='s' and r['when']>=issued)
        assert first_add-request['when']<=3,(kind,rate,'slow publication')
        early_disc=[r for r in tap.records if r['op']=='DSCO' and request['when']<r['when']<first_add]
        assert not early_disc,(kind,rate,'published only after DSCO')
        collected=[]
        for index in range(4):
            wait(lambda:len(items())>index,10,'native prepared successor')
            selected_item=items()[index]
            if index:
                # The sample-exact decimation replay models a natural boundary.
                with sonos.lock:
                    sonos.position['RelTime'] = '00:00:03'
                wait(lambda: float(cli('time ?', mac)[-1]) >= 3, 3, 'native preceding end position')
                select_item(index)
            wait(lambda:int(cli('playlist index ?',mac)[-1])==index,3,'native LMS identity')
            resource=selected_item['resource']
            target=rate if rate<=48000 else 44100 if rate==88200 else 48000
            assert ('sampleFrequency' not in resource or int(resource['sampleFrequency'])==target) and resource['bitsPerSample']=='24',resource
            import http.client
            from urllib.parse import urlsplit
            u=urlsplit(selected_item['uri']);c=http.client.HTTPConnection(u.netloc,timeout=8)
            from served_queue_audio import RowReader
            c.request('GET',u.path+('?' + u.query if u.query else ''))
            response=c.getresponse()
            served = RowReader(response)
            body = served.read_wav()
            served_length = served.header.wire_length
            c.close()
            expected_frames=rate*4//(rate//target)
            assert len(body)==44+expected_frames*6 and int(response.getheader('Content-Length'))==served_length,(len(body),resource)
            assert struct.unpack_from('<I',body,24)[0]==target
            if 'size' in resource:assert int(resource['size'])==served_length
            collected.append(body[44:])
        raw=(source_pcm.astype(np.int64)*256).astype('<i4');raw.tofile(base/'native-reference.raw')
        if rate>48000:
            result=subprocess.check_output([str(ROOT/'third_party/yeney-core/decimator-fixture'),str(rate),str(base/'native-reference.raw'),str(base/'native-reference-out.raw')],text=True)
            expected=np.fromfile(base/'native-reference-out.raw',dtype='<i4').reshape(-1,2).astype(np.int64)
            expected=np.clip(np.where(expected>=0,(expected+128)//256,-((-expected+128)//256)),-2**23,2**23-1).astype('<i4')
        else:expected=source_pcm
        assert b''.join(collected)==raw24(expected),(kind,rate,'PCM discontinuity at join')
        if kind=='lengthalac':
            assert not [r for r in tap.records if r.get('event')=='STMn' and r['when']>=issued]
            print(f'PASS real LMS M4A length album {rate} -> {target}: elst, iTunSMPB original/priming/padding, short/zero final packet; exact WAV bytes, three continuous joins, matching index, no STMn',flush=True)
            cli('stop',mac)
            continue
        before=len(packets('STMs'));seek_adds=len(sonos.actions('AddURIToQueue'));seek_start=time.monotonic();cli('time 2',mac)
        wait(lambda:len(packets('STMs'))>before,3,'native hi-res seek restart')
        seek_add=sonos.actions('AddURIToQueue')[-1][3]
        seek_request=next(r for r in tap.records if r.get('command')=='s' and r['when']>=seek_start)
        # Short seek payloads may finish during the SOAP takeover; exact
        # source count is available before the boundary, independently of EOF.
        if kind=='flac':
            assert 'exact remaining=' in (base/'bridge.log').read_text().split('queue command strm s')[-1]
        with sonos.lock: seek_uri=sonos.position['TrackURI']
        seek_resource=next(item for item in items() if item['uri']==seek_uri)['resource']
        assert seek_uri == selected_item['uri'], (seek_uri, selected_item)
        assert seek_resource['duration'] == selected_item['resource']['duration']
        u=urlsplit(seek_uri);connection=http.client.HTTPConnection(u.netloc,timeout=8)
        connection.request('HEAD',u.path);response=connection.getresponse();response.read()
        assert response.status==200 and int(response.getheader('Content-Length'))==served_length
        connection.close()
        assert len(sonos.actions('AddURIToQueue')) == seek_adds
        assert 'decision=in-item' in (base/'bridge.log').read_text(), (base/'bridge.log').read_text()[-4000:]
        print(f'PASS real LMS native {kind} album {rate} -> {target}: first publication {first_add-request["when"]:.3f} s before DSCO, exact WAV sizes, three PCM-continuous joins, matching LMS index; seek {time.monotonic()-seek_start:.3f} s',flush=True)
        cli('stop',mac)
    unknown_track=next(t for t in tracks if t['url'].endswith('unknown-96000.flac'))
    cli('stop',mac);before_add=len(sonos.actions('AddURIToQueue'));issued=time.monotonic()
    cli('playlistcontrol cmd:load track_id:'+unknown_track['id'],mac)
    wait(lambda:len(sonos.actions('AddURIToQueue'))>before_add,15,'unknown-count sealed item')
    when=sonos.actions('AddURIToQueue')[-1][3]
    assert any(r['op']=='DSCO' and issued<r['when']<when for r in tap.records),'unknown count published before EOF'
    cli('stop',mac)
    print('PASS real LMS unknown STREAMINFO count: sealed publication remains after DSCO, exact produced length',flush=True)
    assert 'Stream pacing:' not in (base/'bridge.log').read_text(),'relay emitted stream pacing diagnostics'
    print('PASS real LMS local relay: no stream-pacing lines during album and controls',flush=True)
    def playback():
        return json.loads((base/('stream-pacing-'+b'Study'.hex()+'.json')).read_text())['playback']
    remote_path=base/'radio.flac';remote_path.write_bytes((base/'library/0.flac').read_bytes())
    subprocess.run(['metaflac','--add-padding=65536',str(remote_path)],check=True)
    remote=Remote(remote_path.read_bytes())
    mp3=Remote((ROOT/'third_party/yeney-core/tests/fixtures/gapless-0.mp3').read_bytes(),kind='mp3')
    endless=Remote((ROOT/'third_party/yeney-core/tests/fixtures/gapless-0.mp3').read_bytes(),kind='mp3',endless=True)
    remote96=Remote((base/'library/hires-96000.flac').read_bytes())
    # A 92 ms source deliberately queues its successor before transport
    # confirmation, exercising the pending-handoff versus idle distinction.
    unknown=Remote((ROOT/'third_party/yeney-core/tests/fixtures/gapless-0.mp3').read_bytes(),kind='mp3',unknown_length=True)
    extra_remotes.extend([mp3,endless,remote96,unknown])
    def stage(urls):
        cli('stop',mac);cli('playlist clear',mac)
        for url in urls:cli('playlist add '+url,mac)
        wait(lambda:int(cli('playlist tracks ?',mac)[-1])==len(urls),15,'staged source playlist')
    def remote_start(source,label):
        stage([source.url])
        fields=cli('status 0 1 tags:u',mac)
        additions=len(sonos.actions('AddURIToQueue'));before=len(packets('STMs'))
        sonos.stream_audio=b''
        started=time.monotonic();cli('play',mac)
        wait(lambda:sonos.transport_state=='PLAYING' and
             ((playback().get('reason')=='remote-finite' and len(sonos.actions('AddURIToQueue'))>additions) or
              (playback().get('path')=='stream' and len(getattr(sonos,'stream_audio',b''))>128)),3,label+' immediate remote audio')
        delay=time.monotonic()-started
        fields=cli('status 0 1 tags:u',mac)
        assert 'remote:1' in fields,fields
        wait(lambda:len(packets('STMs'))>before,3,label+' STMs')
        identity(0)
        if playback()['reason']=='remote-finite':
            assert playback()['path']=='relay' and playback()['owned'],playback()
            print(f'PASS real LMS remote {label}: positive duration, remote-finite relay, start {delay:.3f} s (<3 s)',flush=True)
        else:
            assert len(sonos.actions('AddURIToQueue'))==additions,'unknown/live source touched queue'
            assert playback()['reason']=='remote-source' and not playback()['owned'],playback()
            print(f'PASS real LMS remote {label}: no finite duration, stream path, audio start {delay:.3f} s (<3 s), no queue mutation',flush=True)
    remote_start(remote,'HTTP FLAC')
    remote_start(remote96,'HTTP 96000 Hz FLAC')
    if playback()['path']=='relay':
        assert items()[0]['resource']['sampleFrequency']=='48000' and items()[0]['resource']['bitsPerSample']=='24'
    else:
        header=getattr(sonos,'stream_audio',b'')
        assert header[:4]==b'fLaC' and int.from_bytes(header[18:26],'big')>>44==48000,header[:40]
    print('PASS real LMS remote native 96000 -> 48000 Hz, 24-bit, progressive path selection',flush=True)
    remote_start(mp3,'HTTP MP3')
    remote_start(endless,'endless HTTP MP3')
    live_audio_before=len(sonos.stream_audio)
    time.sleep(4)
    assert sonos.transport_state=='PLAYING' and playback()['path']=='stream'
    assert len(sonos.stream_audio)>live_audio_before,'endless source stopped producing audio'
    cli('stop',mac)
    stage([next(t['url'] for t in tracks if t['id']==ids[0]),unknown.url,
           next(t['url'] for t in tracks if t['id']==ids[1])])
    mixed_log_start=len((base/'bridge.log').read_text())
    before=len(packets('STMs'));cli('play',mac)
    wait(lambda:playback().get('path')=='relay' and len(packets('STMs'))>before,10,'mixed initial local relay')
    identity(0)
    # The strict speaker supplies the natural final-item boundary. No URI
    # switch or Stop may precede this evidence, even though next strm s arrived.
    wait(lambda:'path=relay reason=local-source' in (base/'bridge.log').read_text())
    wait(lambda:'path-pending path=stream waiting=audible-end' in (base/'bridge.log').read_text()[mixed_log_start:],10,'remote successor held until boundary')
    assert playback()['path']=='relay' and sonos.uri.startswith('x-rincon-queue:'),playback()
    with sonos.lock:
        sonos.position['RelTime']='00:00:24';sonos.transport_state='STOPPED'
    wait(lambda:playback()['path']=='stream' and sonos.uri.startswith('http://'),5,'local -> remote boundary')
    identity(1)
    assert sonos.stream_metadata['title']=='Loopback endless radio',sonos.stream_metadata
    wait(lambda:playback()['path']=='relay' and len(items())>=1 and sonos.transport_state=='PLAYING',35,'remote -> local drained boundary')
    identity(2)
    wait(lambda:(base/'bridge.log').read_text()[mixed_log_start:].count('path-handoff path=')>=2,3,'both measured handoff gaps')
    text=(base/'bridge.log').read_text()
    assert 'path-handoff path=stream gap_ms=' in text and 'path-handoff path=relay gap_ms=' in text
    assert sum(r['op']=='HELO' for r in tap.records)==1
    mutations=[r['request'] for r in proxy.records if not (' status ' in r['request'] or r['request'].endswith(' ?'))]
    assert mutations==([] if hires_only else [mac+' pause 1',mac+' pause 0',mac+' stop']),mutations
    gaps=re.findall(r'path-handoff path=(relay|stream) gap_ms=(\d+)',text)
    print('PASS real LMS source boundaries: local -> remote -> local, preserved prior path until end, matching indexes 0/1/2, measured gaps '+repr(gaps)+', no CLI mutation or extra HELO',flush=True)

finally:
    failures=[]
    if proxy:proxy.closing=True
    if sonos:sonos.closing=True
    def cleanup(action):
        try:action()
        except Exception as error:failures.append(error)
    cleanup(lambda:stop(bridge))
    if tap:
        cleanup(tap.close);(base/'slimproto.json').write_text(json.dumps(tap.records,indent=2))
    if proxy:
        cleanup(proxy.close);(base/'cli.json').write_text(json.dumps(proxy.records,indent=2))
    if sonos:
        (base/'sonos-requests.json').write_text(json.dumps(sonos.requests,indent=2))
        def ownership_restored():
            owned={entry[1]['EnqueuedURI'] for entry in sonos.actions('AddURIToQueue')}
            assert not any(i['uri'] in owned for i in sonos.items) and sonos.crossfade,'owned cleanup/crossfade'
            if radio_only:
                assert sonos.items == sonos.original and not sonos.last_save, 'stream touched queue'
                return
            assert sonos.verified_save and sonos.snapshots[sonos.last_save]==sonos.original,'verified Before YeneY backup'
        # A terminated unreachable room cannot restore the renderer while it
        # is offline. These cases check their exact cleanup traffic explicitly.
        if (not volume_only and not name_only and not identity_only and
                os.environ.get('YENEY_REACH_CASE') not in ('gone', 'back')):
            cleanup(ownership_restored)
        cleanup(sonos.close)
    if remote:cleanup(remote.close)
    for source in extra_remotes:cleanup(source.close)
    cleanup(lambda:stop(lms));bridge_log.close();lms_log.close()
    if nav_media and tap:
        def native_alac_wire():
            starts = [r for r in tap.records if r.get('op') == 'strm' and r.get('command') == 's']
            assert starts and all(bytes.fromhex(r['body'])[2] in ([ord('f')] if nav_media == 'flac' else [ord('l'), ord('f')] if nav_media.startswith('converted-flac') else [ord('l')]) for r in starts), 'ALAC variant silently transcoded on the wire'
            print('PASS lossless wire: native codecs=' + repr(sorted({chr(bytes.fromhex(r['body'])[2]) for r in starts})), flush=True)
        cleanup(native_alac_wire)
        (base/'server-prefs.txt').write_text((base/'prefs/server.prefs').read_text())
    (base/'owner-cli.json').write_text(json.dumps(OWNER_CLI,indent=2))
    active_error=sys.exc_info()[1]
    if os.environ.get('YENEY_REAL_LMS_NAV_INVARIANTS') == '1':
        for line in (base/'bridge.log').read_text().splitlines():
            if any(key in line for key in ('queue window seek ', 'queue window replace ', 'worker fault=', 'relay fault=', 'terminate', 'what():')):
                print('EVIDENCE ' + line, flush=True)
    if failures and (active_error is None or isinstance(active_error,SystemExit) and active_error.code in (None,0)):
        raise failures[0]
    if active_error is None or isinstance(active_error, SystemExit) and active_error.code in (None, 0):
        succeeded(base)
