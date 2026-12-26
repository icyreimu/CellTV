#!/usr/bin/env python3
"""A made-up TV provider for testing: Xtream Codes, a playlist, HLS, films and series.

    test/make-media.sh            once, makes the pictures and sounds
    python3 test/provider.py      http on 127.0.0.1:8099
    python3 test/provider.py --demo    a small, tidy channel list, for screenshots
    python3 test/provider.py --many    also 60,000 films and 15,000 series
    python3 test/provider.py --https   https too, on port 8443, with a certificate made for the occasion

Login: viewer, password: p@ss w&rd. Channels from 200 on start in the middle of the stream like real
ones, and every fifth of them loses packets. /get.php refuses with error 884 like some providers do.
Of the channel icons, some are missing, damaged, huge, slow, or on a server that does not exist.
/free.m3u is a playlist of free channels as broadcasters offer them: behind addresses that forward to
another server, with picture and sound apart, as DASH, or not for every country. It needs --https.
With --log, every request is printed with its time.
"""
import base64, functools, http.server, json, math, os, random, ssl, struct, subprocess, sys, threading, time, urllib.parse as U, zlib
D = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'media', '')
DEMO = '--demo' in sys.argv
MANY = '--many' in sys.argv
PASSWORD = 'p@ss w&rd'

DEMO_GROUPS = {
    'News': ['Morning News', 'World Report', 'City News', 'Weather Now', 'Business Hour'],
    'Sport': ['Match Day', 'Running TV', 'Mountain Bikes', 'Table Tennis Live'],
    'Documentaries': ['Deep Ocean', 'How Bridges Work', 'Night Sky', 'Forest Life', 'Old Machines'],
    'Films': ['Classic Cinema', 'Film Night', 'Silent Era'],
    'Music': ['Jazz Cellar', 'Piano Hour', 'Garage Bands'],
    'Kids': ['Story Time', 'Puppet Show', 'Science Club'],
}

# ---- made-up logos, drawn from formulas ----
def png(w, h, lines):       # lines of red, green, blue, opacity
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(b''.join(b'\0' + bytes(l) for l in lines), 6)) + chunk(b'IEND', b''))

COLOURS = [(236, 92, 80), (64, 156, 255), (255, 186, 56), (72, 200, 140), (180, 110, 240), (250, 130, 60), (80, 210, 220), (240, 110, 170)]
def shape(k, x, y):         # -1..1 each; 0 nothing, 1 first colour, 2 second colour
    r, a = math.hypot(x, y), math.atan2(y, x)
    if k == 0: return 1 if r < .62 else 2 if abs(math.hypot(x * .55, (y + x * .35) * 1.9) - .62) < .1 else 0
    if k == 1: return 0 if max(abs(x), abs(y)) > .9 else 2 if -.35 < x < .55 and abs(y) < (.55 - x) * .62 else 1
    if k == 2: return next((1 + i % 2 for i, t in enumerate((.1, -.35, .35, -.8)) if abs(x + .69 - i * .46) < .17 and t < y < .85), 0)
    if k == 3: return 1 if r < .5 else 2 if r < .95 and math.cos(a * 8) > .45 else 0
    if k == 4: return 2 if math.hypot(x - .45, y + .5) < .22 else 1 if y < .8 and y > -.5 + abs(x + .25) * 1.5 or y < .8 and y > 0 + abs(x - .5) * 1.6 else 0
    if k == 5: return next((i % 2 + 1 for i in range(3) if abs(y - .5 * (i - 1) - .16 * math.sin(x * 5)) < .13 and abs(x) < .95), 0)
    if k == 6: return 1 if r < .55 + .38 * math.cos(a * 5 + math.pi / 2) ** 2 * (1 if math.cos(a * 5 + math.pi / 2) > 0 else 0) else 0
    if k == 7: return 0 if r > .92 else 0 if math.hypot(x - .42, y + .2) < .68 else 1
    if k == 8: return 2 if r < .2 else 1 if abs(a) < .8 and (abs(r - .5) < .1 or abs(r - .85) < .1) or abs(a) > 2.34 and (abs(r - .5) < .1 or abs(r - .85) < .1) else 0
    if k == 9: return 0 if abs(x) + abs(y) > .95 else 2 if abs(x) + abs(y) < .45 else 1
    if k == 10: return 0 if r > .93 else 2 if (math.floor(x * 3 + 9) + math.floor(y * 3 + 9)) % 2 else 1
    return 0 if r > .93 else 2 if r < .3 or .5 < r < .7 else 1

@functools.lru_cache(maxsize=200)
def logo(n, size=100):
    k = n * 5 % 12; one = COLOURS[n % 8]; two = COLOURS[(n * 3 + 5) % 8] if n % 3 else (245, 245, 250); lines = []
    for j in range(size):
        l = []
        for i in range(size):
            c = [shape(k, (i + u) / size * 2 - 1, (j + v) / size * 2 - 1) for u in (.25, .75) for v in (.25, .75)]
            m = [one if q == 1 else two for q in c if q]
            l += [sum(q[t] for q in m) // len(m) for t in range(3)] + [255 * len(m) // 4] if m else [0, 0, 0, 0]
        lines.append(l)
    return png(size, size, lines)

@functools.lru_cache(maxsize=1)
def huge():
    a, b = [240, 60, 60, 255] * 1300, [60, 90, 230, 255] * 1300
    return png(3900, 2800, [(a + [0] * 5200 + b) if j < 1400 else (b + [0] * 5200 + a) for j in range(2800)])

# where the icon of number n is, and what happens there
def icon_url(n):
    k = n % 40
    return ('http://server.dead/icon/%d.png' if k == 37 else 'http://127.0.0.1:9/icon/%d.png' if k == 38 else
            'https://localhost:8443/icon/%d.png' if k == 39 else 'http://127.0.0.1:8099/icon/%d.png') % n

def cats(names): return [{'category_id': str(i), 'category_name': n} for i, n in enumerate(names)]

if DEMO:
    LIVE_CATS = cats(DEMO_GROUPS)
    LIVE = [{'name': n, 'category_id': str(i)} for i, g in enumerate(DEMO_GROUPS) for n in DEMO_GROUPS[g]]
    LIVE = [dict(c, num=i + 1, stream_id=300 + i, stream_icon=f'http://127.0.0.1:8099/icon/{i}.png') for i, c in enumerate(LIVE)]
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
    # as wordy as real panels are
    LIVE += [{'num': i, 'name': f'Channel {i} — a rather long name that does not fit in the row at all',
              'stream_type': 'live', 'stream_id': i, 'stream_icon': icon_url(i // 2),
              'epg_channel_id': f'channel{i}.example', 'added': '1612345678', 'is_adult': '0', 'category_id': str(i % 40),
              'category_ids': [i % 40], 'custom_sid': '', 'tv_archive': 0, 'direct_source': '', 'tv_archive_duration': 0,
              'thumbnail': ''} for i in range(200, 30200)]
    FILM = 'A Test Film (2024)'
    EPG = ['Evening News', 'Wetter für morgen']

MOVIES = [{'num': 1, 'name': FILM, 'stream_id': 900, 'category_id': 7, 'container_extension': 'mp4'}]
SERIES = [{'num': 1, 'name': 'A Test Series', 'series_id': 55, 'category_id': '8'}]
if MANY:
    MOVIES += [{'num': i, 'name': f'Film number {i} (2{i % 25:03d})', 'stream_type': 'movie', 'stream_id': 100000 + i,
                'stream_icon': f'https://image.example.org/t/p/w600_and_h900_bestv2/{i * 7919:x}abcdef.jpg', 'rating': '6.5',
                'rating_5based': 3.3, 'added': '1612345678', 'is_adult': '0', 'category_id': str(700 + i % 60),
                'category_ids': [700 + i % 60], 'container_extension': 'mkv' if i % 3 else 'mp4', 'custom_sid': '',
                'direct_source': ''} for i in range(2, 60002)]
    SERIES += [{'num': i, 'name': f'Series number {i}', 'series_id': 200000 + i, 'cover': f'https://image.example.org/{i}.jpg',
                'plot': 'Two people meet, and things happen that neither of them \\"expected\\". ' * 4, 'cast': 'A. Nobody, B. Someone',
                'director': '', 'genre': 'Drama / Comedy', 'releaseDate': '2019-01-01', 'last_modified': '1612345678',
                'rating': '7', 'category_id': str(800 + i % 20)} for i in range(2, 15002)]
EPISODES = {'1': [{'id': '901', 'episode_num': 1, 'title': 'Pilot {odd} "title"', 'container_extension': 'mp4', 'season': 1}],
            '2': [{'id': '902', 'episode_num': 1, 'title': 'Return', 'container_extension': 'mp4', 'season': 2}]}
b64 = lambda t: base64.b64encode(t.encode()).decode()
API = {
    None: {'user_info': {'auth': 1, 'status': 'Active', 'exp_date': '1830000000'}, 'server_info': {}},
    'get_live_categories': LIVE_CATS, 'get_live_streams': LIVE,
    'get_vod_categories': [{'category_id': '7', 'category_name': 'Drama'}],
    'get_vod_streams': MOVIES,
    'get_series_categories': [{'category_id': '8', 'category_name': 'Comedy'}],
    'get_series': SERIES,
    'get_series_info': {'info': {'name': 'x'}, 'episodes': EPISODES},
    'get_short_epg': {'epg_listings': [{'title': b64(EPG[0]), 'start': '2026-12-23 18:00:00'}, {'title': b64(EPG[1]), 'start': 'x'}]},
}
READY = {id(o): json.dumps(o).encode() for o in API.values()}     # so that tests do not measure this script
# ---- free channels: name, address ----
FREE = [('Forwarded', '/go/relinker.htm?cont=1&output=7'), ('Forwarded, several versions', '/go/relinker.htm?cont=2'), ('Several versions', '/cdn/apart/master.m3u8'),
        ('DASH and HLS', '/cdn/a.isml/manifest.mpd'), ('DASH and HLS, other name', '/cdn/b/channel.mpd?sec=1'), ('DASH and HLS, other folder', '/cdn/DASH/c/live.mpd'),
        ('DASH, numbered', '/dash/number/live.mpd'), ('DASH, by time', '/dash/time.isml/manifest.mpd'), ('DASH, in parts', '/dash/parts/live.mpd'), ('DASH, forwarded', '/go/relinker.htm?cont=6'),
        ('DASH, a film', '/dash/film/film.mpd'), ('DASH, copy-protected', '/dash/locked/live.mpd'), ('DASH, HEVC only', '/dash/hevc/live.mpd'), ('DASH, empty', '/cdn/d/channel.mpd'), ('Not in this country', '/go/relinker.htm?cont=3'), ('A web page', '/cdn/page'), ('A forwarded stream', '/go/relinker.htm?cont=4'),
        ('A forwarded film', '/go/relinker.htm?cont=5'), ('With advertisements', '/go/relinker.htm?cont=7'), ('Gone', '/cdn/gone.m3u8'), ('Refused', '/cdn/refused')]
FREE += [('Channel %d' % i, '/go/relinker.htm?cont=%d' % (i % 2 + 1)) for i in range(len(FREE), 38)]
CDN = 'https://localhost:8443'
GO = {'1': CDN + '/cdn/whole/live.m3u8?token=a%2Fb', '2': CDN + '/cdn/apart/master.m3u8', '3': CDN + '/cdn/video_no_available.mp4', '4': CDN + '/live/viewer/x/106.ts', '5': CDN + '/film.mp4', '6': CDN + '/dash/number/live.mpd?token=1&other=2', '7': CDN + '/cdn/v1/master/12ab/channel/Live.m3u8?ads.name=%7BNAME%7D&ads.id=1'}
def free_list(): return ('#EXTM3U\n' + ''.join('#EXTINF:-1 group-title="Free" tvg-logo="%s/logo/%d.png",%s\n%s%s\n' % (CDN, i, n, 'http://127.0.0.1:8099' if a.startswith('/go/') else CDN, a) for i, (n, a) in enumerate(FREE))).encode()
VERSIONS = '#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="low",NAME="it",DEFAULT=YES,URI="bad.m3u8"\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="best",NAME="second, with a comma",URI="bad.m3u8"\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="best",NAME="it",DEFAULT=YES,AUTOSELECT=YES,URI="sound.m3u8"\n' + ''.join('#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=9%s,BANDWIDTH=%s,RESOLUTION=%s,CODECS="%s,mp4a.40.2",AUDIO="%s"\n%s\n' % (b, b, r, c, a, u) for b, r, c, a, u in (
    ('800000', '640x360', 'avc1.4d401e', 'low', 'low1.m3u8'), ('1800000', '960x540', 'avc1.4d401f', 'low', 'low2.m3u8'), ('4000000', '1280x720', 'avc1.64001f', 'best', 'picture.m3u8'),
    ('5000000', '1920x1080', 'hvc1.1.6.L120.90', 'best', 'hevc.m3u8'), ('9000000', '3840x2160', 'avc1.640033', 'best', 'uhd.m3u8')))
def shifted(b, more):
    """An MP4 piece whose time is moved: in the box tfdt, and in sidx."""
    b = bytearray(b)
    for box in (b'tfdt', b'sidx'):
        i = b.find(box)
        while i >= 0:
            at = i + (8 if box == b'tfdt' else 16); old = b[i + 4]; f = '>Q' if old else '>I'
            struct.pack_into(f, b, at, (struct.unpack_from(f, b, at)[0] + more) % (1 << (64 if old else 32))); i = b.find(box, i + 4)
    return bytes(b)

# DASH as live channels send it. The 60 seconds of cmaf/ go round, with times that run on.
V_SCALE, A_SCALE = 12800, 48000
def dash(kind):
    now = time.time(); q = lambda t: time.strftime('%Y-%m-%dT%H:%M:%S', time.gmtime(t)) + '.%03dZ' % (t % 1 * 1000)
    head = lambda born, more='', update=4: '<?xml version="1.0" encoding="utf-8"?>\n<!-- made up & only for tests > -->\n<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="dynamic" availabilityStartTime="%s" publishTime="%s" minimumUpdatePeriod="PT%dS" minBufferTime="PT12S" timeShiftBufferDepth="PT1H0M0S" %s>\n' % (q(born), q(now // 4 * 4), update, more)
    lock = '<ContentProtection schemeIdUri="urn:mpeg:dash:mp4protection:2011" value="cenc" cenc:default_KID="0"/>' if kind == 'locked' else ''
    codec = 'hvc1.1.6.L120.90' if kind == 'hevc' else 'avc1.64001f'
    def sets(v, a): return ('<AdaptationSet id="0" mimeType="video/mp4" segmentAlignment="true">%s\n%s<Representation id="uhd" bandwidth="9000000" width="3840" height="2160" codecs="avc1.640033"/>\n'
        '<Representation id="best" bandwidth="4000000" width="1280" height="720" codecs="%s"></Representation><Representation id="low" bandwidth="400000" width="640" height="360" codecs="%s"/></AdaptationSet>\n'
        '<AdaptationSet contentType="audio" lang="it"><Representation id="best" mimeType="audio/mp4" bandwidth="96000" codecs="mp4a.40.2" audioSamplingRate="48000"><AudioChannelConfiguration value="2"/>%s</Representation></AdaptationSet>\n'
        '<AdaptationSet contentType="audio" lang="en"><Representation id="other" mimeType="audio/mp4" bandwidth="196000" codecs="mp4a.40.2">%s</Representation></AdaptationSet>\n'
        '<AdaptationSet mimeType="application/ttml+xml"><Representation id="text" bandwidth="1"/></AdaptationSet>') % (lock, v, codec, codec, a, a)
    if kind in ('number', 'locked', 'hevc'):
        t = '<SegmentTemplate timescale="%d" duration="%d" startNumber="1" media="$RepresentationID$/n-%s-$Number%%09d$.mp4" initialization="$RepresentationID$/n-%s-init.mp4"/>'
        return head(1700000000, 'suggestedPresentationDelay="PT20S"') + '<Period id="1" start="PT0S">' + sets(t % (V_SCALE, V_SCALE * 4, 'v', 'v'), t % (A_SCALE, A_SCALE * 4, 'a', 'a')) + '</Period></MPD>'
    if kind == 'time.isml':          # times since 1970, several pieces of equal length in one line, the oldest first
        n = int(now / 4); first = n - 100
        t = lambda k, scale: '<SegmentTemplate timescale="%d" media="QualityLevels($Bandwidth$)/t-%s-$Time$.mp4" initialization="$RepresentationID$/t-%s-init.mp4"><SegmentTimeline><S t="%d" d="%d" r="%d"/><S d="%d"/></SegmentTimeline></SegmentTemplate>' % (scale, k, k, first * 4 * scale, scale * 4, n - first - 2, scale * 4)
        return head(0, '', 2) + '<BaseURL>dash/</BaseURL><Period start="PT0S">' + sets(t('v', V_SCALE), t('a', A_SCALE)) + '</Period></MPD>'
    o = head(1700000000); born = 1700000000                  # a new period every 40 seconds, whose times begin anywhere
    for k in range(int((now - born) / 40) - 3, int((now - born) / 40) + 1):
        n = int(min(10, (now - born - k * 40) / 4)); zero = k % 7 * 100
        if not n: continue
        t = lambda c, scale: '<SegmentTemplate timescale="%d" presentationTimeOffset="%d" startNumber="%d" media="p%d-%s-$Number$.mp4" initialization="n-%s-init.mp4"><SegmentTimeline><S t="%d" d="%d"%s/></SegmentTimeline></SegmentTemplate>' % (scale, zero * scale, 5, k, c, c, zero * scale, 4 * scale, ' r="%d"' % (n - 1) if n > 1 else '')
        o += '<Period id="%d" start="PT%dS"%s>' % (k, k * 40, ' duration="PT40S"' if n == 10 else '') + sets(t('v', V_SCALE), t('a', A_SCALE)) + '</Period>'
    return o + '</MPD>'
def dash_piece(name):
    """n-v-000000012.mp4, t-a-Time.mp4 or pPERIOD-v-Number.mp4"""
    how, c, n = name[:-4].split('-'); scale = V_SCALE if c == 'v' else A_SCALE
    if n == 'init': return open(D + 'cmaf/%s.mp4' % c, 'rb').read()
    n = int(n)
    if how == 'n': n -= 1; at = n * 4; late = 1700000000 + at + 4
    elif how == 't': at = n // scale; n = at // 4; late = at + 4
    else: k = int(how[1:]); n -= 5; at = k % 7 * 100 + n * 4; late = 1700000000 + k * 40 + n * 4 + 4; n += k * 10
    if time.time() < late or time.time() > late + 3600: return None
    return shifted(open(D + 'cmaf/%s%d.m4s' % (c, n % 15), 'rb').read(), (at - n % 15 * 4) * scale)

def pieces(first, name, count, seconds=4):
    """A live playlist: the last six of an endless row of pieces."""
    n = int(time.time() / seconds); o = '#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:5\n#EXT-X-MEDIA-SEQUENCE:%d\n' % (n - 6)
    if first: o += '#EXT-X-MAP:URI="%s"\n' % first
    for i in range(n - 6, n): o += ('#EXT-X-DISCONTINUITY\n' if i % count == 0 else '') + '#EXTINF:4.0,\n%s\n' % (name % (i % count))
    return o.encode()

STREAMS = [('live.ts', 0), ('sd.ts', 0), ('hd.ts', 0), ('i50.ts', 0), ('live.ts', .002)]

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass
    def setup(self): self.note('connected'); super().setup()
    def note(self, what):
        if '--log' in sys.argv: sys.stdout.write('%.3f %s\n' % (time.time(), what)); sys.stdout.flush()

    def empty(self, code, **headers):
        self.send_response(code, 'x')
        for k, v in headers.items(): self.send_header(k, v)
        self.send_header('Content-Length', '0'); self.end_headers()

    def json(self, o):          # in odd-sized chunks, as real servers do
        b = READY.get(id(o)) or json.dumps(o).encode()
        self.send_response(200); self.send_header('Transfer-Encoding', 'chunked'); self.end_headers()
        for i in range(0, len(b), 60001):
            c = b[i:i + 60001]; self.wfile.write(b'%x\r\n' % len(c) + c + b'\r\n')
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

    def send(self, b, kind='image/png'):
        self.send_response(200); self.send_header('Content-Type', kind); self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b)

    def icon(self, n):
        k = n % 40
        if DEMO or k < 28: return self.send(logo(n % 96))
        if k == 28: return self.empty(404)
        if k == 29: return self.send(logo(3)[:-300])
        if k == 30: return self.send(b'<html><body>Not here</body></html>' * 30, 'text/html')
        if k == 31: return self.empty(302, Location='/icon/%d.png' % (n - 31))
        if k == 32: time.sleep(3); return self.send(logo(n % 96))
        if k == 33: return self.send(huge())
        if k == 34: time.sleep(40); return
        if k == 35: return self.send(b'\xff\xd8' + bytes(3000000))
        if k == 36: return self.empty(503)
        self.send(logo(n % 96))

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

    def cdn(self, p):
        hls = 'application/vnd.apple.mpegurl'
        if '..' in p: return self.empty(400)
        if p == 'v1/master/12ab/channel/Live.m3u8': return self.send(b'#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1280x720\n../../../manifest/12ab/channel/7f-7f/0.m3u8\n', hls)
        if p == 'v1/manifest/12ab/channel/7f-7f/0.m3u8': return self.send(pieces('', '../../../../segment/./v%d.ts', 15), hls)
        if p in ('apart/master.m3u8', 'a.isml/index.m3u8', 'b/channel.m3u8'): return self.send(VERSIONS.encode(), hls)
        if p in ('whole/live.m3u8', 'HLS/c/live.m3u8'): return self.send(pieces('', 'v%d.ts', 15), hls)
        if p.endswith('/picture.m3u8'): return self.send(pieces('v.mp4', 'v%d.m4s', 15), hls)
        if p.endswith('/sound.m3u8'): return self.send(pieces('a.mp4', 'a%d.m4s', 15), hls)
        if p.endswith('.mpd'): return self.send(b'<?xml version="1.0" encoding="utf-8"?>\n<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="dynamic"></MPD>', 'application/dash+xml')
        if p == 'page': return self.send(b'<!DOCTYPE html>\n<html><title>Hello</title></html>', 'text/html')
        if p == 'video_no_available.mp4': return self.file(D + 'film.mp4')
        if p == 'refused': return self.empty(403)
        f = D + ('hls/' if p.endswith('.ts') else 'cmaf/') + p.split('/')[-1]
        return self.file(f) if p.endswith(('.ts', '.m4s', '.mp4')) and os.path.isfile(f) else self.empty(404)

    def do_GET(self):
        u = U.urlparse(self.path); q = dict(U.parse_qsl(u.query)); p = u.path
        self.note('ask ' + (q.get('action', 'login') if q else p))
        try:
            if p == '/player_api.php':
                if q.get('password') != PASSWORD: return self.json({'user_info': {'auth': 0}})
                if q.get('action') in API: return self.json(API[q.get('action')])
            elif p == '/get.php': return self.empty(884)
            elif p.startswith('/icon/'): return self.icon(int(p[6:].split('.')[0]))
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
            elif p == '/free.m3u': return self.send(free_list(), 'audio/x-mpegurl')
            elif p == '/go/relinker.htm' and self.server.server_port == 8099: return self.empty(302, Location=GO[q['cont']])
            elif p.startswith('/dash/') and self.server.server_port == 8443:
                kind = p.split('/')[2]
                if kind == 'film': return self.file(D + p[1:]) if os.path.isfile(D + p[1:]) else self.empty(404)
                if p.endswith('.mpd'): return self.send(dash(kind).encode(), 'application/dash+xml')
                b = dash_piece(p.split('/')[-1]) if '/low/' not in p and '/other/' not in p else None
                return self.send(b, 'video/mp4') if b else self.empty(404)
            elif p.startswith('/logo/'): return self.send(logo(int(p[6:].split('.')[0]), 200))
            elif p.startswith('/cdn/') and self.server.server_port == 8443: return self.cdn(p[5:])
            elif p == '/real/live.ts': return self.live('live.ts')
            elif p.startswith(('/movie/', '/series/')): return self.file(D + 'film.mp4')
            elif '..' not in p and os.path.isfile(D + p[1:]): return self.file(D + p[1:])
            self.empty(404)
        except (BrokenPipeError, ConnectionResetError): pass
        finally: self.note('end ' + (q.get('action', 'login') if q else p))

def secure(port):
    c, k = D + 'cert.pem', D + 'key.pem'
    if not os.path.exists(c):
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', k, '-out', c, '-days', '3650',
                        '-subj', '/CN=localhost', '-addext', 'subjectAltName=DNS:localhost,IP:127.0.0.1'], check=True, capture_output=True)
    x = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); x.load_cert_chain(c, k)
    s = http.server.ThreadingHTTPServer(('127.0.0.1', port), Handler); s.socket = x.wrap_socket(s.socket, server_side=True)
    threading.Thread(target=s.serve_forever, daemon=True).start()

if '--https' in sys.argv: secure(8443)
http.server.ThreadingHTTPServer(('127.0.0.1', 8099), Handler).serve_forever()
