#!/usr/bin/env python3
"""Stands in for GitHub's releases, to test the updater. usage: update-server.py FOLDER PORT

FOLDER holds c.pem and k.pem (a certificate for github.com and downloads.test), EBOOT.BIN (the "new"
program) and the text file "mode", which decides how the server behaves:
  ok  same  older  norelease  insecure  badsum  cut  broken  evil
sim/sim connects to it instead of GitHub when FAKEGITHUB=PORT is set. The certificate must be added to
data/cacert.pem in a separate test build; never release that build.
"""
import hashlib, http.server, os, re, ssl, sys, time
SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'src', 'celltv.h')
CURRENT = re.search(r'APP_VERSION "([^"]+)"', open(SRC).read()).group(1)
D = sys.argv[1] + '/'
RELEASES = '/icyreimu/CellTV/releases/'

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass

    def send(self, code, body=b'', cut=False, **headers):
        self.send_response(code)
        self.send_header('Content-Security-Policy', "default-src 'none'; " + 'a' * 4180)   # as long as GitHub's
        for k, v in headers.items(): self.send_header(k, v)
        self.send_header('Content-Length', str(len(body))); self.end_headers()
        if cut: body = body[:len(body) // 2]; self.close_connection = True
        for i in range(0, len(body), 200000): self.wfile.write(body[i:i + 200000]); time.sleep(.02)

    def do_GET(self):
        mode = open(D + 'mode').read().strip(); path = self.path.split('?')[0]
        new = open(D + 'EBOOT.BIN', 'rb').read()
        if mode == 'norelease': return self.send(404)
        if path.startswith(RELEASES):
            host = 'http://downloads.test:8099' if mode == 'insecure' else 'https://downloads.test'
            return self.send(302, Location=host + '/f/' + path.split('/')[-1] + '?sig=' + 'x' * 1500)
        if path == '/f/update.txt':
            version = {'same': CURRENT, 'older': '0.1.9', 'evil': '../../x'}.get(mode, '99.0.0')
            sha = '0' * 64 if mode == 'badsum' else hashlib.sha256(new).hexdigest()
            text = f'version={version}\nsize={len(new)}\nsha256={sha}\nnotes=Only a test.\n'
            return self.send(200, b'version=99.0.0\n' if mode == 'broken' else text.encode())
        if path == '/f/EBOOT.BIN': return self.send(200, new, cut=mode == 'cut')
        self.send(404)

server = http.server.ThreadingHTTPServer(('127.0.0.1', int(sys.argv[2])), Handler)
context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); context.load_cert_chain(D + 'c.pem', D + 'k.pem')
server.socket = context.wrap_socket(server.socket, server_side=True)
server.serve_forever()
