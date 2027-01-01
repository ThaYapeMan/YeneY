"""Acceptance through the real application; every endpoint is loopback."""
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
import re
import http.client
import json
import xml.etree.ElementTree as ET
import os
from pathlib import Path
import signal
import socketserver
import struct
import subprocess
import sys
import tempfile
tempfile.tempdir = (os.environ.get('TMPDIR') or '/var/tmp')
import threading
import time
from urllib.parse import quote, urlsplit
from xml.sax.saxutils import escape, quoteattr
from queue_sonos_fake import Coordinator, Handler, ROOT, request, SERVICES, PATHS
sys.path.insert(0, str(ROOT/'third_party/yeney-core/tests'))
from fake_lms import LMS, HTTP, SongQueue
from relay_audio import wav
from served_queue_audio import RowReader

def alac(seconds=24):
    # Repeat a complete independently encoded ALAC sample, rebuilding the MP4
    # timing/size/offset tables. No encoder or third-party implementation copied.
    template=(ROOT/'third_party/yeney-core/tests/fixtures/queue-alac-seek.m4a').read_bytes()
    def atom(kind,body):return struct.pack('>I4s',len(body)+8,kind)+body
    def table(kind):
        i=template.index(kind);n=struct.unpack_from('>I',template,i-4)[0]
        return template[i+4:i+n-4]
    size=struct.unpack_from('>I',table(b'stsz'),12)[0]
    offset=struct.unpack_from('>I',table(b'stco'),8)[0]
    sample=template[offset:offset+size]
    count=(seconds*44100+4095)//4096
    first=struct.unpack_from('>I',template)[0];ftyp=template[:first]
    def rebuild(data,start=0):
        out=b'';pos=0
        while pos<len(data):
            n,kind=struct.unpack_from('>I4s',data,pos);body=data[pos+8:pos+n];pos+=n
            if kind in (b'edts',b'udta',b'mdat',b'free'):continue
            if kind==b'ftyp':continue
            if kind in (b'moov',b'trak',b'mdia',b'minf',b'stbl'):body=rebuild(body,start)
            elif kind==b'stts':body=struct.pack('>IIII',0,1,count,4096)
            elif kind==b'stsz':body=struct.pack('>III',0,size,count)
            elif kind==b'stco':body=struct.pack('>II',0,count)+b''.join(struct.pack('>I',start+i*size) for i in range(count))
            elif kind in (b'mvhd',b'mdhd'):
                scale=struct.unpack_from('>I',body,12)[0]
                body=body[:16]+struct.pack('>I',round(count*4096*scale/44100))+body[20:]
            elif kind==b'tkhd':body=body[:20]+struct.pack('>I',round(count*4096*1000/44100))+body[24:]
            out+=atom(kind,body)
        return out
    moov=rebuild(template)
    moov=rebuild(template,len(ftyp)+len(moov)+8)
    return ftyp+moov+atom(b'mdat',sample*count)

class Device(Handler):
    def action(self,service,action,args):
        if action=='GetPositionInfo' and self.server.uri.startswith('http://') and getattr(self.server,'consume_stream',False):
            seconds=int(time.monotonic()-getattr(self.server,'stream_started',time.monotonic()))
            self.server.position['RelTime']=f'{seconds//3600:02}:{seconds//60%60:02}:{seconds%60:02}'
        if action=='GetPositionInfo' and getattr(self.server,'clocked',False):
            seconds=max(0,int(time.monotonic()-getattr(self.server,'clock_base',time.monotonic())))
            self.server.position['RelTime']=f'{seconds//3600:02}:{seconds//60%60:02}:{seconds%60:02}'
        if action=='SetAVTransportURI' and args['CurrentURI'].startswith('http://'):
            if args.get('CurrentURIMetaData'):
                metadata=ET.fromstring(args['CurrentURIMetaData'])
                self.server.stream_metadata={n.tag.rsplit('}',1)[-1]:n.text for n in metadata.iter()}
            self.server.uri=args['CurrentURI'];self.server.stream_uri=args['CurrentURI']
            self.server.position=dict(Track='1',TrackURI=args['CurrentURI'],RelTime='00:00:00')
            return {},None
        if action=='Play' and self.server.uri.startswith('http://'):
            self.server.transport_state='PLAYING'
            self.server.stream_started=time.monotonic()
            self.server.position=dict(Track='1',TrackURI=self.server.uri,RelTime='00:00:00')
            def fetch():
                c,r=request(self.server.uri)
                try:
                    if getattr(self.server,'consume_stream',False):
                        while not self.server.closing:
                            data=r.read1(4096)
                            if not data:break
                            self.server.stream_audio=getattr(self.server,'stream_audio',b'')+data
                    else:self.server.stream_audio=r.read(128)
                except (OSError,http.client.HTTPException):pass
                finally:c.close()
            threading.Thread(target=fetch,daemon=True).start()
            return {},None
        values,fault=super().action(service,action,args)
        model=getattr(self.server,'device_audio',None)
        if model and action=='Pause':model.pause()
        if model and action=='Play' and model.paused:model.resume()
        if model and action=='Seek' and args['Unit']=='REL_TIME':
            model.seek(sum(int(v)*scale for v,scale in zip(args['Target'].split(':'),(3600,60,1))))
        if action=='GetPositionInfo' and getattr(self.server,'position_hook',None):
            values=dict(values)
            hook=self.server.position_hook;self.server.position_hook=None;hook()
        if action=='Browse' and service=='Queue' and getattr(self.server,'browse_hook',None):
            hook=self.server.browse_hook;self.server.browse_hook=None;hook()
        if action=='GetMediaInfo' and getattr(self.server,'media_hook',None):
            hook=self.server.media_hook;self.server.media_hook=None;hook();time.sleep(.08)
        if action=="Play" and getattr(self.server,"stopped_play",False):self.server.transport_state="STOPPED"
        if action=="GetTransportInfo":values["CurrentTransportStatus"]=getattr(self.server,"transport_status","OK")
        return values,fault
    def do_GET(self):
        self.path = '/description.xml'
        super().do_GET()
    def do_SUBSCRIBE(self):
        if self.server.all_silent:
            self.withhold_answer()
            return
        if 'ZoneGroupTopology' in self.path:
            self.server.topology_callback = self.headers.get('CALLBACK', '').strip('<>') or getattr(self.server, 'topology_callback', '')
        if 'RenderingControl' in self.path:
            key='group_volume_callback' if 'GroupRenderingControl' in self.path else 'volume_callback'
            setattr(self.server,key,self.headers.get('CALLBACK','').strip('<>') or getattr(self.server,key,''))
        if 'AVTransport' in self.path:
            self.server.callback = self.headers.get('CALLBACK', '').strip('<>') or getattr(self.server, 'callback', '')
        self.send_response(200); self.send_header('SID','uuid:binary'); self.send_header('TIMEOUT','Second-1800')
        self.send_header('Content-Length','0'); self.end_headers()
    def do_UNSUBSCRIBE(self): self.do_SUBSCRIBE()
    def do_POST(self):
        action = self.headers['SOAPAction'].strip('"').split('#')[1]
        service = next((name for name in SERVICES if name in self.path), 'AVTransport')
        if action in ('GetVolume','GetMute','SetVolume','SetMute','GetGroupVolume','GetGroupMute','SetGroupVolume','SetGroupMute','SnapshotGroupVolume'):
            if self.server.all_silent:
                self.withhold_answer()
                return
            group='Group' in action
            service='GroupRenderingControl' if group else 'RenderingControl'
            assert self.path=='/MediaRenderer/'+service+'/Control'
            assert self.headers['SOAPAction'].strip('"')=='urn:schemas-upnp-org:service:'+service+':1#'+action
            root=ET.fromstring(self.rfile.read(int(self.headers['Content-Length'])))
            args={n.tag.rsplit('}',1)[-1]:n.text for n in list(list(root)[0])[0]}
            assert args['InstanceID']=='0'
            assert group or args['Channel']=='Master'
            mute='Mute' in action
            field=('group_' if group else '')+('muted' if mute else 'volume')
            if action=='SnapshotGroupVolume':
                self.server.group_snapshot=True
                if not hasattr(self.server,'volume_writes'): self.server.volume_writes=[]
                self.server.volume_writes.append((time.monotonic(),action,None))
                values=''
            elif action.startswith('Set'):
                if action=='SetGroupVolume':
                    assert getattr(self.server,'group_snapshot',False),'group snapshot required'
                    self.server.group_snapshot=False
                value=int(args['DesiredMute' if mute else 'DesiredVolume'])
                assert 0<=value<=(1 if mute else 100)
                setattr(self.server,field,value)
                if not hasattr(self.server,'volume_writes'): self.server.volume_writes=[]
                self.server.volume_writes.append((time.monotonic(),action,value))
                values=''
            else:
                tag='CurrentMute' if mute else 'CurrentVolume'
                values=f'<{tag}>{getattr(self.server,field,0 if mute else 20)}</{tag}>'
            self.send('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                      f'<u:{action}Response xmlns:u="urn:schemas-upnp-org:service:{service}:1">'
                      +values+f'</u:{action}Response></s:Body></s:Envelope>');return
        self.path=PATHS[service]
        super().do_POST()

# Keep the imitation's mutation checks on both native navigation paths.
def native_reasons(owner, cmd, reasons):
    if owner.native_flac:
        reasons['playlist index 1'] = ('speaker-nav', 'lazy-pcm-get')
        if hasattr(owner.native_flac, 'rewind') and cmd.startswith('time '):
            reasons[cmd] = ('speaker-rewind',)


def native_selection(owner, cmd):
    # Rewinds restart the held track. Next selects the lazy successor.
    if hasattr(owner.native_flac, 'rewind') and cmd.startswith('time '):
        owner.native_flac.rewind(int(cmd.split()[1]))
        return True
    if owner.native_flac and cmd == 'playlist index 1':
        owner.index = owner.cli_index = 1
        owner.lms.strm('q')
        owner.model.advance()
        return True
    return False


# Track discovery separately so the command lists still expose every mutation.
def absent_plugin(output, owner, mac, cmd):
    if cmd not in ('exactposition ?', 'yeneylink ?'):
        return False
    if cmd == 'exactposition ?':
        owner.exact_position_probes += 1
    else:
        owner.link_probes = getattr(owner, 'link_probes', 0) + 1
    output.write((mac + ' ' + cmd[:-1] + '%3F\n').encode())
    output.flush()
    return True


class CLI(socketserver.ThreadingTCPServer):
    allow_reuse_address=True
    daemon_threads=True
    def __init__(self, owner):
        self.owner=owner
        class Client(socketserver.StreamRequestHandler):
            def handle(self):
                for wire in self.rfile:
                    line=wire.decode().strip()
                    if line.startswith('players '):
                        self.wfile.write((line+' count%3A0\n').encode());self.wfile.flush();continue
                    if line=='listen 1':
                        self.wfile.write(b'listen 1\n');self.wfile.flush();continue
                    mac,cmd=line.split(' ',1)
                    deadline=time.monotonic()+2
                    while not hasattr(owner,'mac') and time.monotonic()<deadline:time.sleep(.01)
                    assert mac==owner.mac and '%' not in mac, line
                    if absent_plugin(self.wfile, owner, mac, cmd):
                        continue
                    owner.commands.append(cmd)
                    if cmd.startswith('mixer '):
                        field='lms_mute' if cmd.startswith('mixer muting ') else 'lms_volume'
                        if cmd.endswith('?'):
                            answer=cmd[:-1].rstrip() if field=='lms_mute' and not hasattr(owner,field) else cmd[:-1]+str(getattr(owner,field,50))
                        else:
                            setattr(owner,field,int(cmd.split()[-1]));answer=cmd
                            if field=='lms_volume' and getattr(owner,'lms_mute',0):owner.lms_mute=0
                        self.wfile.write((mac+' '+answer+'\n').encode());self.wfile.flush();continue
                    if not cmd.startswith('status ') and not cmd.endswith('?'):
                        reasons={'stop':('speaker-stop','speaker-source-change','room-fault','group-member','track-fault-limit'),'pause 1':('speaker-pause',),'pause 0':('speaker-resume',)}
                        native_reasons(owner, cmd, reasons)
                        assert cmd in reasons,('unapproved LMS mutation',cmd)
                        text=(owner.base/'bridge.log').read_text()
                        assert any('LMS mutation reason='+r+' command='+cmd in text for r in reasons[cmd]),('mutation without speaker reason',cmd)
                    if cmd in ('pause 1','play') or (cmd.startswith('playlist index ') and not cmd.endswith('?')):
                        time.sleep(getattr(owner,'cli_delay',0))
                    if cmd in ('mode ?','playlist index ?','time ?'):
                        if cmd=='mode ?': value=getattr(owner,'cli_mode','play')
                        elif cmd=='playlist index ?': value=str(getattr(owner,'cli_index',max(0,owner.model.playing-1)))
                        else: value=str(getattr(owner,'cli_time',owner.source_ms/1000))
                        self.wfile.write((mac+' '+cmd[:-1]+value+'\n').encode());self.wfile.flush();return
                    if cmd.startswith('status '):
                        fields=[f'mode:{getattr(owner,"cli_mode","play")}',f'playlist_cur_index:{owner.index if owner.index is not None else max(0,owner.model.playing-1) if owner.model else 0}',
                                f'playlist_tracks:{len(owner.order)}', f'time:{owner.source_ms/1000}', f'playlist_timestamp:{owner.revision}']
                        entries=list(enumerate(owner.order))
                        if cmd.split()[2]=='1':
                            current=owner.index if owner.index is not None else max(0,owner.model.playing-1)
                            entries=entries[current:current+1]
                        for at,i in entries:
                            # Native downloads need a numeric LMS id and a file extension.
                            native = getattr(owner, "native_flac", False)
                            fields += [f'playlist index:{at}', f'id:{-100-i}' if owner.remote_sources else f'id:{i+1}' if native else f'id:track {i}:encoded',f'title:{owner.titles[i]}',
                                       f'duration:{owner.remote_duration if owner.remote_sources else 24}','artist:Artist <one>',f'album:{owner.albums[i] if i<len(owner.albums) else "Album & fixture"}',f'url:http://fixture.invalid/{i}' if owner.remote_sources else f'url:file:///fixture/{i}.flac' if native else f'url:file:///fixture/{i}']
                        reply=' '.join(quote(f,safe='') for f in fields)
                    else: reply=''
                    self.wfile.write((quote(line,safe=': ')+(' '+reply if reply else '')+'\n').encode())
                    self.wfile.flush()
                    if native_selection(owner, cmd):
                        continue
                    if cmd.startswith('playlist index '):
                        owner.cli_index=int(cmd.split()[-1])
                        owner.model.streaming=int(cmd.split()[-1])+1
                    if cmd.startswith('time '):owner.cli_time=float(cmd.split()[-1])
                    if cmd=='pause 1':owner.cli_mode='pause'
                    elif cmd in ('play','pause 0'):owner.cli_mode='play'
                    elif cmd=='stop':owner.cli_mode='stop'
                    if cmd.startswith('time ') or cmd.startswith('playlist index '):
                        owner.lms.strm('q')
                        if owner.refetch_audio:
                            index=owner.index if owner.index is not None else max(0,owner.model.playing-1)
                            body=owner.bodies[index];delay=owner.refetch_delay
                            source=HTTP(body,first=len(body)//2 if delay else None,delay=delay);owner.sources.append(source)
                            owner.lms.strm('s',source,fmt='f',rate=owner.rates[index])
                        else:
                            index=owner.index if owner.index is not None else max(0,owner.model.playing-1)
                            source=HTTP(owner.bodies[index]);owner.sources.append(source)
                            owner.lms.strm('s',source,fmt='f',rate=owner.rates[index])
                        owner.lms.strm('u')
                    elif cmd=='pause 1':
                        if getattr(owner,'pause_flush',False):owner.lms.strm('q')
                        owner.lms.strm('p')
                    elif cmd in ('play','pause 0'):
                        if cmd=='pause 0' and owner.resume_restart:
                            owner.index=0
                            if owner.resume_changed:owner.source_ms=5000
                            owner.lms.strm('q')
                            source=HTTP(owner.bodies[0]);owner.sources.append(source)
                            owner.lms.strm('s',source,fmt='f',rate=owner.rates[0])
                        else:owner.lms.strm('u')
                    elif cmd=='stop':owner.lms.strm('q')
        super().__init__(('127.0.0.1',9090),Client)
        self.worker=threading.Thread(target=self.serve_forever,daemon=True);self.worker.start()
    def close(self): self.shutdown();self.server_close();self.worker.join()

class Binary:
    def __init__(self, codec='f', rates=(44100,)*4, fade=False, binary=None, slow=False, initial_stop=False, fail_add=False, albums=None, expected_albums=None, stopped_play=False, seconds=24, resume_restart=False, resume_changed=False, partial_source=False, grouped=False, member=False, mode="queue", consume_stream=False, remote_sources=False, remote_duration=0, titles=None, queue_title_prefix=None, initial_foreign=None, crossfade_fault=None, crossfade_race=False, player_options=(), queue_disk_mib=64, partial_bytes=14000, legacy_queue_urls=False, room="Study", backup=None, backup_config=None, configure_speaker=None, native_flac=False):
        self.native_flac = native_flac
        self.titles=titles or [f'Title & {i}' for i in range(len(rates))]
        self.remote_sources=remote_sources
        self.remote_duration=remote_duration
        self.resume_restart=resume_restart
        self.resume_changed=resume_changed
        self.partial_source=partial_source
        self.rates=rates; self.albums=albums if albums is not None else [f'Album & fixture {i//2}' if fade else 'Album & fixture' for i in range(len(rates))]; self.order=list(range(len(rates))); self.index=None; self.source_ms=0; self.revision=1; self.sequence=0; self.refetch_audio=initial_stop; self.refetch_delay=8 if initial_stop and slow else 0; self.bodies={}; self.commands=[];self.model=None;self.sources=[];self.errors=[];self.stopping=False
        self.tmp=tempfile.TemporaryDirectory(prefix='yeney-binary-');self.base=Path(self.tmp.name)
        # Coordinator initialization is reused, but bind the production Sonos port.
        self.sonos=Coordinator(('127.0.0.1',1400),Device)
        self.sonos.room_name = room
        self.sonos.require_backup = backup == "1"
        self.sonos.legacy_queue_urls=legacy_queue_urls
        if initial_foreign:
            self.sonos.uri=initial_foreign
            self.sonos.items=[dict(uri=initial_foreign)]
        self.sonos.crossfade_race=crossfade_race
        self.sonos.crossfade_fault=crossfade_fault
        self.sonos.grouped=grouped or member
        if member:self.sonos.coordinator_uuid="RINCON_OTHER"
        if queue_title_prefix is not None:self.sonos.expected_title_prefix=queue_title_prefix
        self.sonos.consume_stream=consume_stream
        self.sonos.stopped_play=stopped_play
        self.sonos.fail_add=fail_add
        self.sonos.follow_controls=True
        self.sonos.expected_albums=self.albums if expected_albums is None else expected_albums
        if configure_speaker:
            configure_speaker(self.sonos)
        self.exact_position_probes = 0
        self.cli=CLI(self);self.lms=LMS();self.log=open(self.base/'bridge.log','w')
        env=dict(os.environ,YENEY_PLAYBACK_MODE=mode,YENEY_POLL='events',YENEY_QUEUE_DISK_MIB=str(queue_disk_mib),STATE_DIRECTORY=str(self.base))
        if not remote_sources:
            # Local fixture positions can cross a row faster than real time.
            env.setdefault('YENEY_QUEUE_PACING', 'off')
        if backup is not None:
            env['YENEY_QUEUE_BACKUP'] = backup
        if backup_config is not None:
            config = self.base/'config'
            config.write_text(backup_config)
            env['YENEY_CONFIG'] = str(config)
        self.proc=subprocess.Popen([str(binary or ROOT/'yeney'),'--room='+room,'--ip=127.0.0.1',
                                   '--server=127.0.0.1:'+str(self.lms.listener.getsockname()[1])]+list(player_options),stdout=self.log,stderr=self.log,env=env)
        try:
            hello=self.lms.accept()
            self.mac=':'.join(f'{v:02x}' for v in hello['body'][2:8])
        except Exception:
            self.proc.kill();self.proc.wait()
            self.log.close();self.lms.close();self.cli.close();self.sonos.close()
            raise AssertionError((self.base/'bridge.log').read_text())
        def sources():
            for i,rate in enumerate(rates):
                path=self.base/f'{i}.wav';path.write_bytes(wav(rate,seconds,noise=native_flac))
                target=path.with_suffix('.m4a' if codec=='l' else '.flac')
                if codec=='l':
                    body=alac()
                else:
                    subprocess.run(['flac','-s','-f','-o',str(target),str(path)],check=True)
                    body=target.read_bytes()
                self.bodies[i]=body
                if native_flac: native_flac.bodies = self.bodies
                source=HTTP(body,first=partial_bytes if partial_source and i==0 else 16 if slow and i==0 else None,delay=8 if (slow or partial_source) and i==0 else 0);self.sources.append(source)
                yield source,dict(fmt=codec,rate=rate if rate in (44100,48000) else 44100,transition=int(fade),period=10 if fade else 0)
        self.lms.connection.settimeout(30)
        if initial_stop:
            for _ in range(3): self.lms.strm('q')
        self.model=SongQueue(self.lms,sources())
        def read():
            try:
                while not self.stopping:
                    if self.lms.read(eof_ok=True) is None:break
            except Exception as e:
                if not self.stopping:self.errors.append(e)
        self.reader=threading.Thread(target=read,daemon=True);self.reader.start()
    def until(self,predicate,timeout=15):
        end=time.monotonic()+timeout
        while time.monotonic()<end:
            if predicate():return
            if self.errors or self.proc.poll() is not None:break
            time.sleep(.02)
        raise AssertionError((self.errors,(self.base/'bridge.log').read_text()))
    def items(self):
        with self.sonos.lock:return list(self.sonos.items)
    def prepared(self,track):
        entries=self.items()
        if len(entries)<track or 'resource' not in entries[track-1]:return False
        url=urlsplit(entries[track-1]['uri'])
        connection=http.client.HTTPConnection(url.netloc,timeout=2)
        try:
            connection.request('HEAD',url.path+('?' + url.query if url.query else ''))
            response=connection.getresponse();response.read()
            return response.status==200
        finally:connection.close()
    def state(self,track,seconds=0,state='PLAYING'):
        self.until(lambda:len(self.items())>=track and 'resource' in self.items()[track-1])
        rel=f'{int(seconds)//3600:02}:{int(seconds)//60%60:02}:{int(seconds)%60:02}'
        with self.sonos.lock:
            uri=self.sonos.items[track-1]['uri']
            self.sonos.position=dict(Track=str(track),TrackURI=uri,RelTime=rel)
            self.sonos.transport_state=state
            self.sonos.clock_base=time.monotonic()-seconds
        self.sonos.notify_transport()
    def elapsed(self):
        stamp=12345+len(self.lms.packets)
        self.lms.strm('t',value=stamp)
        self.until(lambda:any(p.get('stamp')==stamp for p in self.packets('STMt')))
        return next(p['elapsed'] for p in self.packets('STMt') if p.get('stamp')==stamp)
    def packets(self,event):return [p for p in self.lms.packets if p.get('event')==event]
    def close(self):
        self.sonos.closing=True
        self.stopping=True
        errors=[]
        def close(fn):
            try:fn()
            except Exception as error:errors.append(error)
        self.proc.send_signal(signal.SIGTERM)
        try:self.proc.wait(12)
        except subprocess.TimeoutExpired:
            self.proc.kill();self.proc.wait();errors.append(AssertionError('binary shutdown timeout'))
        self.reader.join(2);self.log.close();close(self.lms.close)
        for source in self.sources:close(source.close)
        close(self.cli.close);close(self.sonos.close)
        if self.proc.returncode:errors.append(AssertionError((self.base/'bridge.log').read_text()))
        if errors:raise errors[0]

def relay_replay():
    h=Binary(rates=(44100,),initial_stop=True,albums=['\x16Het beste uit pop in je moerstaal, Vol. 2'],expected_albums=['Het beste uit pop in je moerstaal, Vol. 2'])
    try:
        h.state(1);h.until(lambda:len(h.packets('STMs'))==1)
        assert len(h.sonos.actions('AddURIToQueue'))==len(h.sonos.actions('Play'))==1
        assert len([p for p in h.lms.packets if p.get('op')=='HELO'])==1
        assert all(c.startswith('status ') for c in h.commands),h.commands
        log=(h.base/'bridge.log').read_text()
        assert 'metadata sanitized mode=queue' in log,log
        status=json.loads((h.base/('stream-pacing-'+b'Study'.hex()+'.json')).read_text())['playback']
        assert status['state']=='PLAYING' and status['owned'] and status['current_owned_item']==re.sub(r'(/yeney/q/)[^/]+', r'\1...', h.sonos.position['TrackURI']),status
        h.lms.strm('p');h.until(lambda:len(h.packets('STMp'))==1)
        h.lms.strm('u');h.until(lambda:len(h.packets('STMr'))==1)
        h.lms.strm('q');h.until(lambda:h.sonos.transport_state=='STOPPED' and not h.items())
        assert all(c.startswith('status ') for c in h.commands),h.commands
        assert h.exact_position_probes == 1, h.exact_position_probes
        assert h.link_probes == 1, h.link_probes
        print('PASS relay field replay: q/q/q+s, sanitized album, one enqueue/Play/HELO, synchronous status, pause/resume/stop, no CLI mutation',flush=True)
    finally:h.close()

def window_history():
    h=Binary(rates=(44100,)*8, seconds=2)
    try:
        for index in range(8):
            title=h.titles[index]
            h.until(lambda:any(i.get('metadata',{}).get('title')==title for i in h.items()))
            ordinal=next(n+1 for n,i in enumerate(h.items()) if i['metadata']['title']==title)
            h.state(ordinal)
            h.until(lambda:len(h.packets('STMs'))>=index+1)
            h.until(lambda:h.items()[0]['metadata']['title']==h.titles[0])
            h.until(lambda:len(h.items())==8)
            entries=h.items()
            position=next(n for n,i in enumerate(entries) if i['metadata']['title']==title)
            assert position==index,entries
            assert len(entries)==8,entries
            for retained in entries[:position+1]:
                url=urlsplit(retained['uri'])
                connection=http.client.HTTPConnection(url.netloc,timeout=10)
                try:
                    connection.request('GET',url.path+('?' + url.query if url.query else ''))
                    response=connection.getresponse();body=RowReader(response).read_wav()
                    assert response.status==200 and len(body)==44+44100*2*6
                    assert body[44:]==b'\0\xe8\x03\0\x18\xfc'*(44100*2)
                finally:connection.close()
            log=(h.base/'bridge.log').read_text()
            assert 'reason=history-limit' not in log,log
        assert all(c.startswith('status ') for c in h.commands),h.commands
        assert len(h.sonos.actions('Play'))==1
        print('PASS production history window: eight local parents, static rows with exact WAV audio, zero history trims, one Play, zero LMS mutations',flush=True)
    finally:h.close()

def window_playlist_edits():
    h=Binary(rates=(44100,)*8, seconds=2)
    try:
        for index in range(3):
            h.until(lambda:any(i.get('metadata',{}).get('title')==h.titles[index] for i in h.items()))
            ordinal=next(n+1 for n,i in enumerate(h.items()) if i['metadata']['title']==h.titles[index])
            h.state(ordinal)
            h.until(lambda:len(h.packets('STMs'))>=index+1)
        h.until(lambda:len(h.items())==8)
        h.index=2
        h.state(3,seconds=1)
        h.until(lambda:h.prepared(4))
        before={i['metadata']['title']:dict(i) for i in h.items()}
        anchor=before[h.titles[2]]['uri']
        # Move a prepared parent before the audible item. The audible URI
        # survives; move is a fenced remove plus a verified insertion.
        h.order=[0,3,2,1,4,5,6,7];h.revision+=1
        h.until(lambda:[i['metadata']['title'] for i in h.items()]==[h.titles[n] for n in (0,3,2,1,4,5,6,7)])
        after={i['metadata']['title']:i for i in h.items()}
        assert all(after[title]==item for title,item in before.items()),(before,after)
        assert h.sonos.position['TrackURI']==anchor
        assert len(h.sonos.actions('Play'))==1
        moved=urlsplit(after[h.titles[3]]['uri'])
        connection=http.client.HTTPConnection(moved.netloc,timeout=10)
        try:
            connection.request('GET',moved.path+('?' + moved.query if moved.query else ''))
            response=connection.getresponse();audio=RowReader(response).read_wav()
            assert response.status==200 and audio[44:]==b'\0\xe8\x03\0\x18\xfc'*(44100*2)
        finally:connection.close()
        # Remove a retained history occurrence without disturbing playback.
        h.order=[3,2,1,4,5,6,7];h.index=1;h.revision+=1
        h.until(lambda:[i['metadata']['title'] for i in h.items()]==[h.titles[n] for n in (3,2,1,4,5,6,7)])
        assert h.sonos.position['TrackURI']==anchor
        # A clear removes the audible identity and explicitly releases. The
        # worker must never answer a read-only LMS edit with a CLI mutation.
        h.order=[];h.index=0;h.revision+=1
        h.until(lambda:not h.items())
        log=(h.base/'bridge.log').read_text()
        assert 'queue window rebuild reason=clear lms_commands=0' in log,log
        assert 'queue window insert ordinal=' in log and 'reason=playlist-change' in log,log
        assert all(command.startswith('status ') for command in h.commands),h.commands
        print('PASS production playlist reconciliation: prepared move preserves URI/DIDL/audio and audible anchor; retained delete; clear releases with zero LMS mutations',flush=True)
    finally:h.close()

def preparing_repeat():
    h=Binary(rates=(44100,),slow=True,initial_stop=True)
    try:
        h.until(lambda:len(h.sources)==1)
        h.lms.strm('s',h.sources[0],fmt='f',rate=44100)
        h.state(1);h.until(lambda:len(h.packets('STMs'))==1)
        assert len(h.sonos.actions('AddURIToQueue'))==len(h.sonos.actions('Play'))==1
        assert 'queue repeated strm s' in (h.base/'bridge.log').read_text()
        print('PASS relay repeated preparing start: one producer, enqueue and Play despite identical strm s before publication',flush=True)
    finally:h.close()

def idle_start():
    h=Binary(rates=(44100,))
    try:
        h.state(1);h.until(lambda:len(h.packets('STMs'))==1)
        h.until(lambda:len(h.packets('STMd'))==1)
        h.state(1,24,'STOPPED');h.until(lambda:len(h.packets('STMu'))==1)
        source=HTTP(h.bodies[0]);h.sources.append(source)
        h.model.streaming=1
        h.lms.strm('s',source,fmt='f',rate=44100)
        h.until(lambda:len(h.packets('STMs'))==2)
        assert len(h.sonos.actions('Play'))==2 and len(h.items())==1
        assert all(c.startswith('status ') for c in h.commands),h.commands
        print('PASS relay idle start: final speaker STOPPED sends STMu once; new strm s without q releases old items and starts once',flush=True)
    finally:h.close()

def rate_guard():
    h=Binary(rates=(64000,))
    try:
        h.until(lambda:len(h.packets("STMn"))==1)
        assert not h.sonos.actions("AddURIToQueue")
        assert "unsupported decimation rate" in (h.base/"bridge.log").read_text()
        print("PASS queue unsupported-family 64000 Hz: STMn once, no AddURIToQueue")
    finally:h.close()

def speaker_faults():
    for status in ('ERROR_UNSUPPORTED_FREQ','OK'):
        h=Binary(rates=(44100,),stopped_play=True)
        try:
            h.until(lambda:len(h.sonos.actions('Play'))==1)
            with h.sonos.lock:
                h.sonos.transport_state='STOPPED'
                h.sonos.transport_status=status
            h.until(lambda:h.commands.count('stop')==1,8)
            time.sleep(.7)
            assert not h.packets('STMn') and h.commands.count('stop')==1 and not h.items()
            text=(h.base/'bridge.log').read_text()
            assert 'playback-fault action=Play uri=' in text and 'TransportStatus='+status in text
            assert 'state=STOPPED audible' not in text
            print('PASS speaker playback fault: '+status+', Stop/release/LMS stop once; no STMn')
        finally:h.close()

def polling():
    h=Binary(rates=(44100,44100))
    try:
        h.until(lambda:len(h.packets('STMs'))==1)
        h.state(1,10)
        time.sleep(3.6)
        for action in ('GetPositionInfo','GetTransportInfo','GetMediaInfo'):
            before=len(h.sonos.actions(action));time.sleep(2)
            count=len(h.sonos.actions(action))-before
            assert count<=4,(action,count)
        h.state(1,21)
        before=len(h.sonos.actions('GetPositionInfo'));time.sleep(.8)
        assert len(h.sonos.actions('GetPositionInfo'))-before>=4
        h.until(lambda:len(h.items())==2)
        h.until(lambda:bool(getattr(h.sonos,'callback','')))
        # Deliver the notification before a polling response can consume the
        # same change; either observer may otherwise win this scheduler race.
        with h.sonos.lock:
            h.state(2,0)
            h.until(lambda:'speaker-change source=GENA' in (h.base/'bridge.log').read_text())
        h.until(lambda:len(h.packets('STMs'))==2,2)
        text=(h.base/'bridge.log').read_text()
        assert 'SOAP action=GetPositionInfo HTTP=200' not in text
        assert 'SOAP action=GetTransportInfo HTTP=200' not in text
        assert 'SOAP action=GetMediaInfo HTTP=200' not in text
        assert 'queue queue' not in text
        assert 'Stream pacing:' not in text and 'stream-pacing room_hex=' not in text
        for field in ('TransportState','TransportStatus','CurrentTrack','CurrentTrackURI','NumberOfTracks','AVTransportURI'):
            assert 'field='+field+' old=' in text,field
        assert 'speaker-change source=GENA' in text and 'relay-change state=' in text
        assert text.count('field=TransportStatus old=')==1,text
        print('PASS queue polling: steady <=2/s per action, 100 ms end/join window, timely STMs, no successful-poll logs or duplicate prefix')
    finally:h.close()

def external_actions():
    for kind in ('port-stop','source','source-error','source-error-guard','source-foreign-item','source-paused','resume-after-lms-pause','stop-after-lms-pause','pause','pause-restart','pause-restart-changed'):
        h=Binary(rates=(44100,),seconds=274 if kind=='port-stop' else 24,resume_restart=kind.startswith('pause-restart'),resume_changed=kind.endswith('-changed'))
        try:
            h.state(1)
            h.until(lambda:len(h.packets('STMs'))==1)
            h.state(1,122 if kind=='port-stop' else 5)
            if kind in ('source-paused','resume-after-lms-pause','stop-after-lms-pause'):
                h.lms.strm('p');h.until(lambda:len(h.packets('STMp'))==1)
                assert all(c.startswith('status ') for c in h.commands),h.commands
            if kind != 'source-error-guard':time.sleep(3.4)
            if kind=='resume-after-lms-pause':
                h.state(1,5,'PLAYING');h.until(lambda:h.commands.count('pause 0')==1)
                assert h.commands.count('pause 1')==0,h.commands
            elif kind.startswith('pause'):
                h.state(1,5,'PAUSED_PLAYBACK')
                h.until(lambda:h.commands.count('pause 1')==1)
                h.state(1,5,'PLAYING')
                h.until(lambda:h.commands.count('pause 0')==1)
                time.sleep(.7)
                assert [c for c in h.commands if not c.startswith('status ')]==['pause 1','pause 0'],h.commands
                if kind.endswith('-changed'):
                    h.until(lambda:len(h.sonos.actions('Play'))==2)
                    assert 'resume echo changed item/time' in (h.base/'bridge.log').read_text()
                else:
                    assert len(h.sonos.actions('Play'))==1 and len(h.sonos.actions('AddURIToQueue'))==1
                if kind=='pause-restart':
                    h.until(lambda:'resume echo adopted' in (h.base/'bridge.log').read_text())
                h.lms.strm('q');h.until(lambda:not h.items())
                assert h.commands.count('stop')==0,h.commands
            else:
                stops=len(h.sonos.actions('Stop'))
                with h.sonos.lock:
                    h.sonos.position.update(TrackURI='',RelTime='00:00:00')
                    h.sonos.transport_state='PLAYING' if kind.startswith('source') else 'STOPPED'
                    if kind=='source-foreign-item':
                        h.sonos.items.append(dict(uri='http://foreign.invalid/app.flac'));h.sonos.update+=1
                        h.sonos.position.update(Track='2',TrackURI='http://foreign.invalid/app.flac')
                    elif kind.startswith('source'):
                        h.sonos.uri='http://new-service.invalid/music'
                        if kind.startswith('source-error'):h.sonos.transport_status='ERROR_UNSUPPORTED_FREQ'
                if kind=='source-error-guard':
                    time.sleep(.3)
                    h.lms.strm('p');time.sleep(.2);h.lms.strm('u')
                    assert len(h.sonos.actions('Pause'))==0 and len(h.sonos.actions('Play'))==1
                h.until(lambda:h.commands.count('stop')==1,4 if kind=='source-error-guard' else 3)
                time.sleep(.7)
                assert h.commands.count('stop')==1 and len(h.sonos.actions('Stop'))==stops,h.commands
                status=json.loads((h.base/('stream-pacing-'+b'Study'.hex()+'.json')).read_text())['playback']
                assert status['state']=='STOPPED' and not status['owned'],status
                if kind=='source-foreign-item':assert h.items()[-1]==dict(uri='http://foreign.invalid/app.flac') and h.sonos.transport_state=='PLAYING'
                elif kind.startswith('source'):assert h.sonos.uri=='http://new-service.invalid/music' and h.sonos.transport_state=='PLAYING'
            print('PASS speaker-originated '+kind+': one intended CLI action, raw MAC/decoded echo, release or pause/resume, no command loop')
        finally:h.close()

def natural_empty_end():
    h=Binary(rates=(44100,))
    try:
        h.state(1);h.until(lambda:len(h.packets('STMs'))==1)
        h.state(1,23)
        time.sleep(.7) # allow one steady poll to retain the final RelTime
        time.sleep(3.2)
        with h.sonos.lock:
            h.sonos.position.update(TrackURI='',RelTime='00:00:00');h.sonos.transport_state='STOPPED'
        h.until(lambda:len(h.packets('STMu'))==1)
        time.sleep(.7)
        assert all(c.startswith('status ') for c in h.commands),h.commands
        print('PASS natural final end with empty URI: STMu once, no LMS stop mutation')
    finally:h.close()

def lms_flush_before_item():
    h=Binary(rates=(44100,),slow=True,initial_stop=True)
    try:
        time.sleep(.2)
        h.lms.strm('f')
        source=HTTP(h.bodies[0]);h.sources.append(source)
        h.lms.strm('s',source,fmt='f',rate=44100)
        h.until(lambda:len(h.packets('STMs'))==1)
        assert not h.packets('STMn') and len(h.sonos.actions('Play'))==1
        assert 'relay fault=queue flushed' not in (h.base/'bridge.log').read_text()
        assert all(c.startswith('status ') for c in h.commands),h.commands
        print('PASS LMS flush before item: cancelled decoder is not a renderer fault, replacement plays once, no CLI echo')
    finally:h.close()

def lms_quit_before_item():
    h=Binary(rates=(44100,),slow=True,initial_stop=True)
    try:
        h.until(lambda:len(h.packets('STMc'))==1)
        h.lms.strm('q')
        source=HTTP(h.bodies[0]);h.sources.append(source)
        h.lms.strm('s',source,fmt='f',rate=44100)
        h.until(lambda:len(h.packets('STMs'))==1)
        assert not h.packets('STMn') and len(h.sonos.actions('Play'))==1
        assert 'producer cancellation occurrence=1 admission_delay_ms=250' in (h.base/'bridge.log').read_text()
        assert all(c.startswith('status ') for c in h.commands),h.commands
        print('PASS LMS q before header: deferred replacement, one Play, no STMn or CLI mutation',flush=True)
    finally:h.close()

def cancelled_audible_stop():
    h=Binary(rates=(44100,),seconds=274,partial_source=True)
    try:
        h.until(lambda:len(h.packets('STMs'))==1)
        assert 'item-end occurrence=1' not in (h.base/'bridge.log').read_text()
        h.lms.strm('f');time.sleep(3.4)
        with h.sonos.lock:h.sonos.position.update(TrackURI='',RelTime='00:00:00');h.sonos.transport_state='STOPPED'
        h.until(lambda:len(h.packets('STMn'))==1)
        assert not h.packets('STMu') and all(c.startswith('status ') for c in h.commands),h.commands
        print('PASS cancelled audible asset: known LMS flush failure sends STMn, never an external-stop CLI command')
    finally:h.close()

def source_change_with_lms_stop():
    h=Binary(rates=(44100,))
    try:
        h.until(lambda:len(h.packets('STMs'))==1)
        stops=len(h.sonos.actions('Stop'))
        with h.sonos.lock:
            h.sonos.uri='http://new-service.invalid/music'
            h.sonos.position.update(TrackURI='http://new-service.invalid/track')
            h.sonos.media_hook=lambda:h.lms.strm('q')
        h.until(lambda:not json.loads((h.base/('stream-pacing-'+b'Study'.hex()+'.json')).read_text())['playback']['owned'])
        assert len(h.sonos.actions('Stop'))==stops and h.sonos.transport_state=='PLAYING'
        assert all(c.startswith('status ') for c in h.commands),h.commands
        print('PASS concurrent source change/LMS stop: in-flight source evidence fences transport, no CLI echo or foreign Stop')
    finally:h.close()

def soap_fault():
    h=Binary(rates=(44100,),fail_add=True)
    try:
        h.until(lambda:h.commands.count('stop')==1)
        time.sleep(.3)
        assert not h.packets('STMn') and not h.sonos.actions('Play')
        assert not h.items() and h.sonos.crossfade
        assert len(h.sonos.actions('Stop'))==1
        log=(h.base/'bridge.log').read_text()
        assert 'errorCode=' in log and 'request=' in log,log
        assert h.commands.count('stop')==1,h.commands
        print('PASS relay SOAP fault: full diagnostic, local release after confirmed queue selection, owned Stop/restore, LMS stop once, no STMn or playlist advance',flush=True)
    finally:h.close()

if __name__=='__main__':
    relay_replay();window_history();window_playlist_edits();preparing_repeat();idle_start();soap_fault();rate_guard();speaker_faults();polling();external_actions();natural_empty_end();lms_flush_before_item();lms_quit_before_item();cancelled_audible_stop();source_change_with_lms_stop()
