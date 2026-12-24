#!/usr/bin/env python3
"""A made-up TV provider for testing: Xtream Codes, a playlist, HLS, films and series.

    test/make-media.sh            once, makes the pictures and sounds
    python3 test/provider.py      http on 127.0.0.1:8099
    python3 test/provider.py --demo    a small, tidy channel list, for screenshots

Login: viewer, password: p@ss w&rd. Channels from 200 on start in the middle of the stream like real
ones, and every fifth of them loses packets. /get.php refuses with error 884 like some providers do.
"""
import base64, http.server, json, os, random, sys, time, urllib.parse as U
D = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'media', '')
DEMO = '--demo' in sys.argv
PASSWORD = 'p@ss w&rd'

DEMO_GROUPS = {
    'News': ['Morning News', 'World Report', 'City News', 'Weather Now', 'Business Hour'],
    'Sport': ['Match Day', 'Running TV', 'Mountain Bikes', 'Table Tennis Live'],
    'Documentaries': ['Deep Ocean', 'How Bridges Work', 'Night Sky', 'Forest Life', 'Old Machines'],
    'Films': ['Classic Cinema', 'Film Night', 'Silent Era'],
    'Music': ['Jazz Cellar', 'Piano Hour', 'Garage Bands'],
    'Kids': ['Story Time', 'Puppet Show', 'Science Club'],
}

def cats(names): return [{'category_id': str(i), 'category_name': n} for i, n in enumerate(names)]

if DEMO:
    LIVE_CATS = cats(DEMO_GROUPS)
    LIVE = [{'name': n, 'category_id': str(i)} for i, g in enumerate(DEMO_GROUPS) for n in DEMO_GROUPS[g]]
    LIVE = [dict(c, num=i + 1, stream_id=300 + i) for i, c in enumerate(LIVE)]
    FILM = 'The Long Way Up (2019)'
    EPG = ['How bridges stay up', 'The quiet valley']
else:
    LIVE_CATS = cats(['News', 'Sport ⚽', 'Documentaries', 'Kids & Family', 'Música'])
    LIVE_CATS += [{'category_id': str(i), 'category_name': f'Region {i}'} for i in range(10, 40)]
    LIVE = [{'num': 1, 'name': 'Test Channel HD', 'stream_id': 101, 'category_id': '0', 'stream_icon': None},
            {'num': '2', 'name': 'SD Classic \\"4:3\\" Ñ', 'stream_id': '102', 'category_id': '0'},
            {'num': 3, 'name': 'Dropping Channel', 'stream_id': 103, 'category_id': '0'},
            {'num': 4, 'name': 'HEVC Channel', 'stream_id': 104, 'category_id': '0'},
            {'num': 5, 'name': 'Refused Channel', 'stream_id': 105, 'category_id': '1'},
            {'num': 6, 'name': 'Widescreen Channel', 'stream_id': 106, 'category_id': '0'}, {'name': None}]
    LIVE += [{'num': i, 'name': f'Channel {i} — a rather long name that does not fit in the row at all',
              'stream_id': i, 'category_id': str(i % 40)} for i in range(200, 30200)]
    FILM = 'A Test Film (2024)'
    EPG = ['Evening News', 'Wetter für morgen']

EPISODES = {'1': [{'id': '901', 'episode_num': 1, 'title': 'Pilot {odd} "title"', 'container_extension': 'mp4', 'season': 1}],
            '2': [{'id': '902', 'episode_num': 1, 'title': 'Return', 'container_extension': 'mp4', 'season': 2}]}
b64 = lambda t: base64.b64encode(t.encode()).decode()
API = {
    None: {'user_info': {'auth': 1, 'status': 'Active', 'exp_date': '1830000000'}, 'server_info': {}},
    'get_live_categories': LIVE_CATS, 'get_live_streams': LIVE,
    'get_vod_categories': [{'category_id': '7', 'category_name': 'Drama'}],
    'get_vod_streams': [{'num': 1, 'name': FILM, 'stream_id': 900, 'category_id': 7, 'container_extension': 'mp4'}],
    'get_series_categories': [{'category_id': '8', 'category_name': 'Comedy'}],
    'get_series': [{'num': 1, 'name': 'A Test Series', 'series_id': 55, 'category_id': '8'}],
    'get_series_info': {'info': {'name': 'x'}, 'episodes': EPISODES},
    'get_short_epg': {'epg_listings': [{'title': b64(EPG[0]), 'start': '2026-12-23 18:00:00'}, {'title': b64(EPG[1]), 'start': 'x'}]},
}
STREAMS = [('live.ts', 0), ('sd.ts', 0), ('hd.ts', 0), ('i50.ts', 0), ('live.ts', .002)]

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass

    def empty(self, code, **headers):
        self.send_response(code, 'x')
        for k, v in headers.items(): self.send_header(k, v)
        self.send_header('Content-Length', '0'); self.end_headers()

    def json(self, o):          # in odd-sized chunks, as real servers do
        b = json.dumps(o).encode()
        self.send_response(200); self.send_header('Transfer-Encoding', 'chunked'); self.end_headers()
        for i in range(0, len(b), 7001):
            c = b[i:i + 7001]; self.wfile.write(b'%x\r\n' % len(c) + c + b'\r\n')
        self.wfile.write(b'0\r\n\r\n')

    def file(self, path):
        size = os.path.getsize(path); r = self.headers.get('Range'); a, b = 0, size - 1
        if r:
            x = r[6:].split('-'); a = int(x[0]); b = int(x[1]) if x[1] else size - 1
        self.send_response(206 if r else 200)
        self.send_header('Accept-Ranges', 'bytes'); self.send_header('Content-Length', str(b - a + 1))
        if r: self.send_header('Content-Range', f'bytes {a}-{b}/{size}')
        self.end_headers()
        with open(path, 'rb') as f:
            f.seek(a); n = b - a + 1
            while n > 0:
                c = f.read(min(65536, n)); n -= len(c); self.wfile.write(c)

    def live(self, name, middle=False, loss=0, seconds=0):
        """Sends a stream at about 1.3 times its own speed, for ever unless seconds is given."""
        b = open(D + name, 'rb').read(); pos = random.randrange(len(b) // 188 // 2) * 188 if middle else 0
        rate = len(b) / {'live.ts': 60, 'demo.ts': 30}.get(name, 40) * 1.3
        self.send_response(200); self.send_header('Connection', 'close'); self.end_headers(); self.close_connection = True
        start = time.time(); sent = 0
        while pos < len(b):
            c = b[pos:pos + 188 * 50]; pos += len(c); sent += len(c)
            if loss: c = b''.join(c[j:j + 188] for j in range(0, len(c), 188) if random.random() > loss)
            self.wfile.write(c)
            ahead = (sent - rate * 1.5) / rate - (time.time() - start)
            if ahead > 0: time.sleep(ahead)
            if seconds and time.time() - start > seconds: return

    def do_GET(self):
        u = U.urlparse(self.path); q = dict(U.parse_qsl(u.query)); p = u.path
        try:
            if p == '/player_api.php':
                if q.get('password') != PASSWORD: return self.json({'user_info': {'auth': 0}})
                if q.get('action') in API: return self.json(API[q.get('action')])
            elif p == '/get.php': return self.empty(884)
            elif p.startswith('/live/'):
                n = p.split('/')[-1][:-3]
                if DEMO: return self.live('demo.ts')
                if n == '101': return self.empty(302, Location='/real/live.ts?t=1')
                if n == '102': return self.live('sd.ts')
                if n == '103': return self.live('live.ts', seconds=4)
                if n == '106': return self.live('wide.ts')
                if n == '104': return self.file(D + 'hevc.ts')
                if n.isdigit() and int(n) >= 200:
                    name, loss = STREAMS[int(n) % 5]; return self.live(name, True, loss)
                return self.empty(403)
            elif p == '/real/live.ts': return self.live('live.ts')
            elif p.startswith(('/movie/', '/series/')): return self.file(D + 'film.mp4')
            elif '..' not in p and os.path.isfile(D + p[1:]): return self.file(D + p[1:])
            self.empty(404)
        except (BrokenPipeError, ConnectionResetError): pass

http.server.ThreadingHTTPServer(('127.0.0.1', 8099), Handler).serve_forever()
