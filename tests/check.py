#!/usr/bin/env python3
"""Runs the app against a made-up SomaFM (stations, songs, pictures, live streams with song titles)
and plays Q2 Pod's part: its requests, its keys, and a stand-in for q2video. Needs ffmpeg.
PART=leave runs the checks of leaving the app instead, with Q2 Pod's screens played.
check.py APP [prefix...]: prefix, such as qemu, runs APP under it. FFMPEG: the ffmpeg the app uses."""
import base64, http.server, json, os, shutil, signal, socket, stat, struct, subprocess, sys, tempfile, threading, time

app, prefix = os.path.abspath(sys.argv[1]), sys.argv[2:]
T = '/tmp/q2-somafm'
tmp = tempfile.mkdtemp()
card = tmp + '/card'
os.makedirs(card)
N = int(os.environ.get('STATIONS', 45)) # 9 or more
ids = ['groovesalad', 'dronezone', 'secretagent'] + [f'st{i}' for i in range(N - 3)]
names = ['Groove Salad', 'Drone Zone', 'The Secret Agent'] + [f'Station {i:02d}' for i in range(N - 3)]
state = {'down': False, 'hits': [], 'song': 0, 'kill': False}
for fmt, name in (('adts', 'aac'), ('mp3', 'mp3')):
    subprocess.run(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'sine=440:r=44100', '-t', '60', '-ac', '2',
                    '-b:a', '128k', '-f', fmt, f'{tmp}/{name}'], check=True)
subprocess.run(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'color=red:s=256x256', '-frames:v', '1', f'{tmp}/a.png'], check=True)

class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def out(self, b, t='application/json'):
        self.send_response(200); self.send_header('Content-Type', t); self.send_header('Content-Length', str(len(b)))
        self.end_headers(); self.wfile.write(b)
    def do_GET(self):
        p = self.path; state['hits'].append(p)
        if state['down']: return self.send_error(503)
        if p == '/channels.json':
            return self.out(json.dumps({'channels': [dict(id=i, title=n, description=f'About {n} &amp; "caf\u00e9"', dj='Rusty',
                genre='ambient|electronic' if k % 2 else 'lounge', listeners=str(1000 - k), image=base + '/a.png', largeimage=base + '/a.png',
                lastPlaying=f'Artist {k} - Song {k} v{state["song"]}', extra=[{'x': [1, None, True, {}]}],
                playlists=[dict(url=f'{base}/{i}256.pls', format='mp3', quality='highest'), dict(url=f'{base}/{i}130.pls', format='aac', quality='highest'),
                           dict(url=f'{base}/{i}32.pls', format='aacp', quality='low')]) for k, (i, n) in enumerate(zip(ids, names))]}).encode())
        if p.startswith('/songs/'):
            now = int(time.time())
            return self.out(json.dumps(dict(id='x', songs=[dict(title=f'T{i}', artist='A\u00e9', album='', date=str(now - 300 * i)) for i in range(5)])).encode())
        if p.endswith('.pls'):
            k = p[1:-4]
            return self.out(f'[playlist]\nnumberofentries=2\nFile1={base}/live/{k}\nFile2={base}/live/{k}\n'.encode(), 'audio/x-scpls')
        if p == '/a.png': return self.out(open(tmp + '/a.png', 'rb').read(), 'image/png')
        if p.startswith('/live/'):
            aac = not p.endswith('256'); data = open(tmp + ('/aac' if aac else '/mp3'), 'rb').read(); step = 16000
            self.send_response(200); self.send_header('Content-Type', 'audio/aac' if aac else 'audio/mpeg')
            self.send_header('icy-br', '128'); self.send_header('icy-metaint', str(step)); self.end_headers()
            try:
                for i in range(0, len(data) - step, step):
                    if state['kill']: return
                    n = 0 if i < step * 6 else 1
                    m = f"StreamTitle='Band {n} - Tune - {n}';StreamUrl='';".encode(); m += b'\0' * (-len(m) % 16)
                    self.wfile.write(data[i:i + step] + bytes([len(m) // 16]) + m); self.wfile.flush()
                    if i > step * 3: time.sleep(.9)
            except OSError: pass
            return
        self.send_error(404)
srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H); srv.daemon_threads = True
base = f'http://127.0.0.1:{srv.server_port}'
threading.Thread(target=srv.serve_forever, daemon=True).start()

sink = tmp + '/q2video'
open(sink, 'w').write(f'''#!/usr/bin/env python3
import os, socket, sys, threading, time
p = {tmp!r} + '/sink.sock'
try: os.unlink(p)
except OSError: pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); s.bind(p)
open({tmp!r} + '/sink.log', 'a').write(' '.join(sys.argv[1:]) + '\\n')
def q():
    while s.recv(8)[:1] != b'q': pass
    os.unlink(p); os._exit(0)
threading.Thread(target=q, daemon=True).start()
while os.read(0, 17640): time.sleep(.08)
os.unlink(p)
'''); os.chmod(sink, 0o755)
caps = tmp + '/caps'
CAPS = 'pages art covers coverat switch progress source nowplaying sections options'
open(caps, 'w').write(CAPS)
open(tmp + '/out', 'w').write('plughw:0,0 h40\n')
env = dict(os.environ, Q2_APP_DIR=card, SOMA_API=base, SOMA_CAPS=caps, SOMA_SINK=sink, SOMA_SINKSOCK=tmp + '/sink.sock',
           SOMA_OUT=tmp + '/out', SOMA_PLAYER=tmp + '/player', SOMA_FFMPEG=os.environ.get('FFMPEG') or shutil.which('ffmpeg'), ASAN_OPTIONS='detect_leaks=0:abort_on_error=0', UBSAN_OPTIONS='halt_on_error=1')
if prefix:
    w = tmp + '/self'; open(w, 'w').write('#!/bin/sh\nshift 0\nexec ' + ' '.join(prefix) + f' {app} "$@"\n'); os.chmod(w, 0o755); env['SOMA_SELF'] = w
proc = None
def start():
    global proc
    proc = subprocess.Popen(prefix + [app], env=env, stderr=open(tmp + '/err', 'a'))
    until(lambda: os.path.exists(T + '.browse.sock'))
def stop():
    t = time.time(); proc.send_signal(signal.SIGTERM); code = proc.wait(10); assert code == 0, code
    assert time.time() - t < 3, 'slow stop'
    assert not [f for f in os.listdir('/tmp') if f.startswith('q2-somafm.') and f != 'q2-somafm.open'], os.listdir('/tmp')
def until(f, secs=20):
    end = time.time() + secs
    while time.time() < end:
        v = f()
        if v: return v
        if proc and proc.poll() is not None: break
        time.sleep(.05)
    raise AssertionError('timed out: ' + open(tmp + '/err').read()[-3000:] + str(st()))
def un(s):
    import urllib.parse; return urllib.parse.unquote(s)
def ask(*a):
    s = socket.socket(socket.AF_UNIX); s.settimeout(16); s.connect(T + '.browse.sock')
    s.sendall(('Q2SPOT/1\n7\t' + '\t'.join(x.replace('%', '%25').replace('\t', '%09') for x in a) + '\n').encode()); s.shutdown(1)
    b = b''
    while (d := s.recv(65536)): b += d
    l = b.decode().split('\n'); assert l[0] == 'Q2SPOT/1' and l[-1] == '' and len(b) <= 65536, b[:200]
    h = l[1].split('\t'); assert h[0] == '7' and len(h) == 4, h
    rows = [[un(f) for f in r.split('\t')] for r in l[2:-1]]; assert all(len(r) == 6 for r in rows) and len(rows) <= 50
    return h[1], un(h[2]), h[3], rows
def st():
    try: return dict(l.split('=', 1) for l in open(T + '.state').read().splitlines())
    except OSError: return {}
def key(c):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); s.sendto(c.encode(), T + '.sock')
def fnv(s):
    h = 2166136261
    for c in s.encode(): h = (h ^ c) * 16777619 & 0xffffffff
    return f'{h:08x}'
def titles(r): return [x[2] for x in r[3]]
class Q2:
    """Q2 Pod's screens: front is list, np (Now Playing), qr, or none of the app's."""
    front, lit, cover, on = 'list', True, None, True
    def run(self):
        k = 0
        while self.on:
            if proc and proc.poll() is None: # its polls, by addon.c's and source.c's timers
                try:
                    raw = open(T + '.state').read() if k % 2 == 0 else self.raw
                    self.raw = raw
                    if self.front == 'np' and self.lit and 'state=none' not in raw:
                        c = raw.split('cover=')[1].split('\n')[0]
                        if c != self.cover: open(T + '.state.jpg', 'rb').read(); self.cover = c
                    if self.front == 'qr' and self.lit and k % 4 == 1: open(T + '.state').read()
                    if self.front == 'list' and self.lit and k % 9 == 0: self.last = ask(*self.op)
                except (OSError, IndexError): pass
            time.sleep(.25); k += 1
    def __init__(self):
        self.op, self.raw = ('menu',), ''
        self.screen(True); self.page(); threading.Thread(target=self.run, daemon=True).start()
    def screen(self, on):
        self.lit = on
        open(tmp + '/p', 'w').write(f'status=stopped\nscreen={"on" if on else "off"}\naccent=ffffff\n'); os.rename(tmp + '/p', tmp + '/player')
    def page(self): open(T + '.open', 'w').write(f'{time.time()}\n')
def sounds(): return os.path.exists(tmp + '/sink.sock')
def ok(name): print('ok', name, flush=True)

def keeps(q, secs, what):
    end = time.time() + secs
    while time.time() < end: assert sounds(), ('stopped: ' + what, end - time.time(), st(), q.cover); time.sleep(.1)
    ok('plays on: ' + what)
def leave():
    start(); q = Q2()
    until(lambda: ask('all')[0] == 'ok')
    assert titles(ask('menu')) == ['Search', 'Favourites', 'All Stations', 'On Now', 'Cover Flow', 'Surprise Me', 'By Genre', 'Recent Songs',
                                   'Listening Stats', 'Settings', 'Support SomaFM', 'Exit SomaFM'], ask('menu')
    for op in (['menu'], ['all'], ['genres'], ['stats'], ['settings'], ['sort'], ['about', 'st1'], ['clear'], ['songs', 'st1']): assert ask(*op)[1] == 'refresh', op
    ok('menu order, and lists asked again')
    assert ask('play', 'st1 all')[1] == 'nowplaying'; q.front = 'np'; until(sounds); keeps(q, 17, 'Now Playing')
    q.front = 'list'; keeps(q, 7, 'the menu'); q.front = 'np'; keeps(q, 7, "Now Playing from the menu's row"); q.front = 'qr'; keeps(q, 8, 'the QR code')
    q.front = 'list'; time.sleep(2.5); q.screen(False); q.front = ''; keeps(q, 8, 'the screen off'); q.screen(True); keeps(q, 7, 'a lock screen'); q.front = 'list'; time.sleep(3)
    q.front = ''; t = time.time(); until(lambda: not sounds(), 8); print('   stopped %.1f s after leaving' % (time.time() - t)); time.sleep(.3)
    assert st()['state'] == 'none' and 'wifi_hold' not in st(), st(); ok('left from the menu: the music stops')
    q.front = 'list'; until(sounds, 8); ok('it was only covered: plays on')
    q.front = ''; until(lambda: not sounds(), 8); q.page(); q.front = 'list'; time.sleep(5); assert not sounds() and st()['state'] == 'none'
    assert titles(ask('menu'))[1] == 'Last Played'; ok('opened again: quiet')
    ask('play', 'st2 all'); q.front = 'np'; until(sounds); q.front = 'none'; t = time.time(); until(lambda: not sounds(), 22); print('   stopped %.1f s after leaving' % (time.time() - t)); ok('left from Now Playing: the music stops')
    q.on = False; ask('play', 'st3 all'); until(sounds); t = time.time(); r = ask('stop'); assert r[:2] == ('ok', ''), r
    until(lambda: not sounds(), 2); print('   stopped %.2f s after Exit' % (time.time() - t)); assert proc.wait(3) == 0
    assert not [f for f in os.listdir('/tmp') if f.startswith('q2-somafm.') and f != 'q2-somafm.open']; ok('Exit SomaFM')

try:
    if os.environ.get('PART') == 'leave':
        leave(); print('all passed'); sys.exit()
    shutil.rmtree(T + '.art', ignore_errors=True)
    for f in os.listdir('/tmp'):
        if f.startswith('q2-somafm.') and not os.path.isdir('/tmp/' + f): os.unlink('/tmp/' + f) # a killed run's
    start()
    r = ask('menu'); assert r[0] == 'ok' and r[3][0][0] == 'search' and 'Last Played' not in titles(r), r
    r = ask('all'); assert r[0] == 'ok' and len(r[3]) == N, r[:3]
    assert titles(r)[:3] == ['Drone Zone', 'Groove Salad', 'The Secret Agent'], titles(r)[:3]
    assert r[3][0][3] == 'About Drone Zone & "café"', r[3][0]
    ok('menu and station list')
    until(lambda: all(os.path.exists(f'{T}.art/{fnv(x[1] + chr(9) + x[4])}.jpg') for x in ask('all')[3]), 90)
    r = ask('flow'); assert r[1] == 'covers'
    for op, rows, px in (('all', ask('all')[3], 128), ('flow', r[3], 160)):
        for x in rows:
            b = open(f'{T}.art/{fnv(x[1] + chr(9) + x[4])}.jpg', 'rb').read(); assert b[:2] == b'\xff\xd8'
        i = b.find(b'\xff\xc0'); assert struct.unpack('>HH', b[i + 5:i + 9]) == (px, px)
    ok('pictures, list and Cover Flow')
    r = ask('play', 'groovesalad all'); assert r[:2] == ('ok', 'nowplaying'), r
    assert st()['state'] == 'playing' and st()['title'] == 'Groove Salad', st()
    until(lambda: st().get('artist') == 'Band 0'); s = st()
    assert s['title'] == 'Tune - 0' and s['album'] == 'Groove Salad' and s['codec'] == 'AAC' and s['bitrate'] == '128', s
    assert len(open(T + '.state').read()) < 1534 and os.path.getsize(T + '.state.jpg') > 300
    until(lambda: os.path.exists(tmp + '/sink.log'))
    assert open(tmp + '/sink.log').read() == '-s plughw:0,0 h40\n' and any('130.pls' in h for h in state['hits'])
    until(lambda: st().get('artist') == 'Band 1', 30); ok('playing, with song changes')
    key('p'); until(lambda: st()['state'] == 'paused', 1.5); assert not os.path.exists(tmp + '/sink.sock')
    key('p'); until(lambda: st()['state'] == 'playing'); until(lambda: st()['artist'].startswith('Band'))
    key('n'); until(lambda: st()['track'] == 'secretagent'); key('b'); key('b'); until(lambda: st()['track'] == 'dronezone')
    key('b'); until(lambda: st()['track'] == ids[-1]); until(lambda: st()['artist'].startswith('Band')); ok('pause, next, previous, round the ends')
    open(tmp + '/out', 'w').write('plug:bluealsa 40\n'); until(lambda: 'plug:bluealsa 40' in open(tmp + '/sink.log').read()); ok('output change')
    until(lambda: st()['artist'].startswith('Band'))
    state['kill'] = True; time.sleep(1.5); state['kill'] = False; time.sleep(1); until(lambda: st()['state'] == 'playing' and st()['artist'].startswith('Band')); ok('a dropped stream comes back')
    r = ask('settings'); assert r[3][0][:4] == ['switch', 'saver', 'Data Saver', 'off'], r
    state['hits'].clear(); assert ask('saver')[:2] == ('ok', ''); until(lambda: any('32.pls' in h for h in state['hits'])); ask('saver'); ok('data saver')
    r = ask('fav', 'dronezone all'); assert r[1] == 'Added to Favourites'; ask('fav', 'st5 now')
    assert titles(ask('favs')) == ['Drone Zone', 'Station 05']; assert ask('flow')[3][0][3].startswith('Favourite · ')
    ask('play', 'dronezone favs'); key('n'); until(lambda: st()['track'] == 'st5'); key('n'); until(lambda: st()['track'] == 'dronezone')
    assert ask('fav', 'st5 favs')[1] == 'Removed from Favourites'; ok('favourites, and Next inside them')
    ask('hidden', 'groovesalad')
    for op in ('all', 'flow', 'now'): assert not [x for x in ask(op)[3] if x[4].startswith('groovesalad ')]
    assert len(ask('hide')[3]) == N and ['switch', 'hidden', 'Groove Salad', 'off', 'groovesalad', ''] in ask('hide')[3]
    assert 'Groove Salad' in titles(ask('search', 'groove')); ask('hidden', 'groovesalad'); assert len(ask('all')[3]) == N; ok('hide')
    ask('sortby', '1'); assert titles(ask('all'))[0] == 'Groove Salad'; ask('sortby', '2'); assert titles(ask('all'))[0] in names; ask('sortby', '0'); ok('sort')
    r = ask('now'); x = [x for x in r[3] if x[4] == 'groovesalad now'][0]; assert x[2:4] == ['Song 0 v0', 'Artist 0 · Groove Salad'] and r[1] == 'refresh', x
    state['song'] = 1; until(lambda: any(x[2] == 'Song 0 v1' for x in ask('now')[3]), 45); ok('On Now refreshes')
    r = ask('genres'); assert [x[2:5] for x in r[3]] == [['Ambient', f'{N // 2} stations', 'ambient'], ['Electronic', f'{N // 2} stations', 'electronic'], ['Lounge', f'{N - N // 2} stations', 'lounge']], r
    assert len(ask('genre', 'lounge')[3]) == N - N // 2; ok('genres')
    seen = set()
    for _ in range(6): b4 = st()['track']; ask('surprise'); assert st()['track'] != b4; seen.add(st()['track'])
    assert len(seen) > 2; ok('surprise')
    r = ask('songs', 'st1'); assert r[3][1][2:4] == ['T0', 'Aé · Now'] and r[3][2][3] in ('Aé · 5 min ago', 'Aé · 6 min ago'), r
    assert ask('about', 'st1')[3][0][2] == 'Station 01'; assert ask('songpick')[3][0][1] == 'songs'; ok('recent songs')
    ask('play', 'st3 all'); until(lambda: st()['artist'].startswith('Band')); until(lambda: 'Top Artists' in titles(ask('stats')), 50)
    r = ask('stats'); assert r[3][0][2] == 'Time Listened' and any(x[0] == 'progress' for x in r[3]) and any(x[2].startswith('Band') and x[3] == '1 song' for x in r[3]), r
    ok('stats')
    stop(); assert os.path.exists(card + '/userdata/stats.txt'); state['down'] = True; start()
    r = ask('menu'); assert r[3][1][:4] == ['action', 'play', 'Last Played', 'Station 03'], r
    assert len(ask('all')[3]) == N and ask('songs')[0] == 'error'; assert any(x[2] == 'Top Artists' for x in ask('stats')[3])
    ask('clearnow'); assert ask('stats')[3][0][2] == 'Nothing yet'; ok('kept on the card, and the list without SomaFM')
    for bad in (b'', b'junk', b'Q2SPOT/1\n', b'Q2SPOT/1\n1\t%zz\n', b'Q2SPOT/1\n1\tplay\n', b'Q2SPOT/1\n1\tplay\t' + b'x' * 7000 + b'\n', b'x' * 9000):
        s = socket.socket(socket.AF_UNIX); s.connect(T + '.browse.sock')
        try: s.sendall(bad); s.shutdown(1); s.recv(999)
        except OSError: pass
        s.close()
    assert ask('menu')[0] == 'ok'; stop(); ok('bad requests, and a clean stop')
    shutil.rmtree(card + '/userdata'); start(); r = ask('all'); assert r[0] == 'error' and r[1] == "Can't reach SomaFM", r; stop(); ok('SomaFM down at first start')
    state['down'] = False
    open(caps, 'w').write('pages'); start(); assert ask('all')[1] == 'refresh' and ask('play', 'st1 all')[1].startswith('Update'); stop(); ok('older firmware')
    err = open(tmp + '/err').read(); assert 'ERROR' not in err and 'runtime error' not in err, err
    print('all passed')
finally:
    if proc and proc.poll() is None: proc.kill()
    e = open(tmp + '/err').read()
    if e: print(e[-3000:])
    shutil.rmtree(tmp)
