"""Offline smoke test for the actual host, Evergreen and the GPU driver.

Run inside the development container with /app mounted from the payload,
renderD128 passed through and --network none. Simulate Matte's UI socket,
including one refused attach and one refused commit.
"""
import array
import http.server
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time

no_gpu = '--no-gpu' in sys.argv
# SIGTERM in place of Matte's stop (with --no-gpu: before Cobalt has a size).
term = '--term' in sys.argv
notifications = []
quit_requested = threading.Event()
# Another app over a playing video, or over a paused one, which the page plays
# on return or leaves paused.
cover_left = '--cover=left-paused' in sys.argv
cover_paused = cover_left or '--cover=paused' in sys.argv
cover = cover_paused or '--cover' in sys.argv
media = cover or '--media' in sys.argv
ended = threading.Event()
streaming = threading.Event()
tracks = {}
positions = []
software = '--software' in sys.argv
offline = '--offline' in sys.argv  # the real page, which --network none keeps away
# A server that takes the connection, then never answers or hangs up at once.
dead = next((a[7:] for a in sys.argv if a in ('--dead=hang', '--dead=close')), None)
pi3 = os.environ.get('MATTE_BOARD') == 'rpi3'
profile = os.environ.get('COBALT_UI', 'auto')
if profile == 'auto':
    profile = '720p' if pi3 else '1080p'
expected = {'720p': (1280,720), '1080p': (1920,1080), 'native': (3840,2160)}[profile]
streams = {}
attached = set()
commits = []
faults = set() if software else {"AttachDmabuf", "Commit"}
if media:
    faults.add('StreamPlay')  # once: not the end of the stream
ready = threading.Event()
reentered = threading.Event()
failed = threading.Event()
video_events = []
stream_calls = []
returned = threading.Event()


class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        if self.path == '/reentered':
            reentered.set()
            self.end_headers()
            return
        if self.path == '/ended':
            ended.set()
            self.end_headers()
            return
        if media and self.path in ('/video.webm', '/video.mp4', '/audio.mp4'):
            data = (Path('target/fixtures') / self.path[1:]).read_bytes()
            self.send_header('Content-Type', 'video/webm' if 'webm' in self.path else ('video/mp4' if 'video' in self.path else 'audio/mp4'))
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        if self.path in ('/pause', '/play'):
            video_events.append(self.path[1:])
            self.end_headers()
            return
        if self.path == '/failed':
            failed.set()
            self.end_headers()
            return
        js = self.path == '/tick.js'
        page = b"""<!doctype html><html><head><title>Test</title></head>
        <body style="color:white;background:#333"><div id="box" style="width:400px;height:400px;background:red">Matte</div>
        <script src="/tick.js"></script></body></html>"""
        script = b"""var box = document.getElementById('box');
        var n = 0;
        function tick() {
          box.style.transform = 'translateX('+ ((n++ * 10) % 500) + 'px)';
          requestAnimationFrame(tick);
        }
        tick();
        // Exercise the real remote-to-DOM path, including focus after resume.
        var search = document.createElement('div');
        search.setAttribute('tabindex', '0');
        search.textContent = 'Search';
        document.body.appendChild(search);
        var keyLog = [];
        document.addEventListener('keydown', function(e) {
          if (e.keyCode === 13) search.focus();
          if (e.keyCode === 27) search.blur();
        });
        document.addEventListener('keyup', function(e) {
          if (e.keyCode === 19 || e.keyCode === 250) return;  // the host's own
          keyLog.push(e.keyCode + (document.activeElement === search ? 'in' : 'out'));
          if (keyLog.join(',') === '39out,13in,27out,13in') {
            var report = new XMLHttpRequest();
            report.open('GET', '/reentered');
            report.send();
          }
        });"""
        if media:
            script += b'var pi3 = true;' if pi3 else b'var pi3 = false;'
            script += b'var coverPaused = %s, coverLeft = %s;' % (
                b'true' if cover_paused else b'false', b'true' if cover_left else b'false')
            script += Path(__file__).with_name('fixture.js').read_bytes()
        data = script if js else page
        self.send_header("Content-Type", "application/javascript" if js else "text/html")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Content-Security-Policy", "default-src 'self'; media-src 'self' blob:; style-src 'self' 'unsafe-inline'")
        self.end_headers()
        self.wfile.write(data)


def send(sock, **message):
    sock.sendall(json.dumps(message).encode() + b'\0')


def event(name, kind, **kwargs):
    send(streams[name], parameters=dict(event=dict(kind=kind, **kwargs)), continues=True)


def end_stream(finished):
    # Matte says so once for each stream it opened, whoever ended it.
    if streaming.is_set():
        streaming.clear()
        send(streams['player'], parameters=dict(kind='ended', url='stream', position_ms=0,
                                                duration_ms=0, finished=finished), continues=True)


def drain(fd, track):
    with os.fdopen(fd, 'rb') as pipe:
        while chunk := pipe.read(8192):
            track.extend(chunk)


def serve(name, sock):
    buf = b""
    received = 0
    pipes = []
    while True:
        chunk, ancillary, _, _ = sock.recvmsg(16384, socket.CMSG_SPACE(16))
        for level, kind, payload in ancillary:
            if (level, kind) == (socket.SOL_SOCKET, socket.SCM_RIGHTS):
                fds = array.array('i')
                fds.frombytes(payload)
                for fd in fds:
                    if name == 'player':
                        pipes.append(fd)
                        continue
                    assert os.fstat(fd).st_size >= expected[0]*expected[1]*4
                    os.close(fd)
                    received += 1
        if not chunk:
            return
        buf += chunk
        while b'\0' in buf:
            raw, buf = buf.split(b'\0', 1)
            req = json.loads(raw)
            method = req['method'].split('.')[-1]
            args = req.get('parameters', {})
            reply = {}
            if method == 'Events':
                streams[name] = sock
                return
            if method in ('AttachDmabuf', 'AttachBuffer'):
                assert (method == 'AttachBuffer') == software
                assert received == 1
                received = 0
            if method in faults:
                faults.remove(method)
                send(sock, error="org.matte.ui.v1.Busy", parameters={})
                continue
            if method.startswith('Stream') or method == 'OpenStream':
                stream_calls.append(method)
            if method == 'CloseStream':
                end_stream(True)
            elif method == 'OpenStream':
                end_stream(False)  # replaced
                streaming.set()
                for key in ('audio_fd', 'video_fd'):
                    if args.get(key) is not None:
                        track = bytearray()
                        tracks.setdefault(key, []).append(track)
                        threading.Thread(target=drain, args=(pipes[args[key]], track), daemon=True).start()
                pipes = []
                if cover_paused and returned.is_set():
                    # Open, on its first picture.
                    send(streams['player'], parameters=dict(kind='progress', url='stream', position_ms=0,
                                                            duration_ms=0, paused=True), continues=True)
            elif method == 'StreamBounds':
                positions.append(args)
            elif method == 'GetRenderNode':
                reply = dict(path=None if no_gpu else "/dev/dri/renderD128")
            elif method == 'Notify':
                notifications.append(args)
            elif method == 'RequestQuit':
                quit_requested.set()
            elif method == 'CreateSurface':
                assert (args['width'], args['height']) == expected
                reply = dict(surface=1)
            elif method in ('AttachDmabuf', 'AttachBuffer'):
                attached.add(args['buffer_index'])
            elif method == 'Commit':
                slot = args['buffer_index']
                assert slot in attached
                if software:
                    event('ui', 'released', buffer_index=slot)
                elif commits:
                    assert commits[-1] != slot
                    event('ui', 'released', buffer_index=commits[-1])
                commits.append(slot)
            elif method == 'Ready':
                ready.set()
            send(sock, parameters=reply)


def listen(name, sock):
    while True:
        conn, _ = sock.accept()
        threading.Thread(target=serve, args=(name, conn), daemon=True).start()


def take(server, taken):
    while True:
        conn, _ = server.accept()
        if dead == 'close':
            conn.close()
        taken.append(conn)


def sample(pid):
    # Process CPU and resident memory over the animation only. These exclude
    # shell compositing, video decode, network traffic and actual scanout.
    root = Path('/proc') / str(pid)
    fields = (root / 'stat').read_text().split()
    cpu = (int(fields[13]) + int(fields[14])) / os.sysconf('SC_CLK_TCK')
    pss = next(int(line.split()[1]) for line in
               (root / 'smaps_rollup').read_text().splitlines() if line.startswith('Pss:'))
    return time.monotonic(), cpu, pss / 1024, len(commits)


if '--serve' in sys.argv:
    http.server.HTTPServer(('127.0.0.1', 8753), Page).serve_forever()

with tempfile.TemporaryDirectory() as root:
    os.environ['MATTE_API_DIR'] = root
    os.environ['COBALT_STATS'] = '1'
    for name in ['ui', 'lifecycle', 'player', 'notify']:
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(root + '/' + name + '.sock')
        listener.listen()
        threading.Thread(target=listen, args=(name, listener), daemon=True).start()
    taken = []
    if dead:
        lonely = socket.create_server(('127.0.0.1', 0))
        port = lonely.getsockname()[1]
        threading.Thread(target=take, args=(lonely, taken), daemon=True).start()
    else:
        server = http.server.HTTPServer(('127.0.0.1', 0), Page)
        port = server.server_port
        threading.Thread(target=server.serve_forever, daemon=True).start()
    proc = subprocess.Popen([sys.argv[1]])
    try:
        until = time.monotonic() + 4
        while not {'ui', 'lifecycle'}.issubset(streams):
            assert time.monotonic() < until and proc.poll() is None
            time.sleep(.01)
        event('lifecycle', 'open', intent=dict(kind='uri',
            uri='https://www.youtube.com/tv' if offline else f'http://127.0.0.1:{port}/'))
        time.sleep(.05)
        if term and no_gpu:
            proc.terminate()
            assert proc.wait(timeout=5) == 0
            print('SIGTERM at launch: clean exit')
            sys.exit(0)
        event('ui', 'resize', width=3840, height=2160)
        if no_gpu:
            assert proc.wait(timeout=5) == 0
            assert quit_requested.is_set() and not ready.is_set() and not commits
            assert notifications == [dict(
                text="Cobalt needs GPU acceleration. Enable 3D graphics and try again.",
                tone="warning", history=True)]
            print('No GPU: warning sent, clean exit')
            sys.exit(0)
        if offline:
            until = time.monotonic() + 15
            while not notifications:
                assert time.monotonic() < until and proc.poll() is None, 'the viewer was not told'
                time.sleep(.05)
            time.sleep(3)  # it stays, and says it once
            assert proc.poll() is None and not quit_requested.is_set()
            assert [(n['tone'], n['history']) for n in notifications] == [('warning', True)]
            # OK triggers a retry (clearing g_error into backoff); Back must still leave.
            event('ui', 'action', action='ok')
            time.sleep(0.1)
            event('ui', 'action', action='back')
            assert proc.wait(timeout=5) == 0 and quit_requested.is_set()
            print('Offline: warning sent, Back leaves')
            sys.exit(0)
        if dead:
            until = time.monotonic() + 15
            while not taken:
                assert time.monotonic() < until and proc.poll() is None, 'no connection'
                time.sleep(.05)
            time.sleep(1)
            tries = len(taken)
            if dead == 'close':
                # At once a new try, which is taken too: no error to answer.
                event('ui', 'action', action='ok')
                until = time.monotonic() + 10
                while len(taken) == tries:
                    assert time.monotonic() < until and proc.poll() is None, 'no new try'
                    time.sleep(.01)
            assert proc.poll() is None and not commits
            event('ui', 'action', action='back')
            assert proc.wait(timeout=5) == 0 and quit_requested.is_set()
            print(f'Dead page ({dead}): Back leaves')
            sys.exit(0)
        assert ready.wait(20), 'no successful commit'
        before = 0
        pace = '--pace' in sys.argv
        for i in range(380 if pace else 240):
            if proc.poll() is not None:
                break
            if i == 10:
                start, cpu, _, count = sample(proc.pid)
            if i == 55:
                event('ui', 'action', action='right')
            if i in (65, 175):
                event('ui', 'action', action='ok')
            if i == 85:
                event('ui', 'action', action='back')
            if i == 100:
                end, consumed, pss, before = sample(proc.pid)
                print(profile, 'CPU UI' if software else 'GPU UI',
                      f'{(before-count)/(end-start):.1f} commits/s, '
                      f'{100*(consumed-cpu)/(end-start):.1f}% of one core, '
                      f'{pss:.1f} MiB PSS', flush=True)
                if cover:
                    # As Matte does: the stream first, "finished".
                    opens = len(tracks['video_fd'])
                    if cover_paused:
                        assert video_events[-1] == 'pause', 'the video was not paused'
                    end_stream(True)
                    event('ui', 'visible', visible=False)
                else:
                    event('lifecycle', 'suspend')
            if i == 130:
                assert len(commits) <= before + 3, 'continued drawing while suspended'
                event('ui', 'resize', width=1280, height=720)
                if cover:
                    assert not ended.is_set(), 'the covered video ended'
                    stream_calls.clear()
                    returned.set()
                    event('ui', 'visible', visible=True)
                else:
                    event('lifecycle', 'resume')
            if cover and i == 170:
                assert not ended.is_set(), 'the video ended on return'
                assert len(tracks['video_fd']) > opens, 'no new stream on return'
            if cover_paused and i == 218:
                # The page or the host played it, and the host paused it.
                assert video_events[-2:] == ['play', 'pause'], video_events
                assert 'StreamPlay' not in stream_calls, 'it moved on return'
            if i == 190:
                event('ui', 'resize', width=3840, height=2160)
            if pace and i == 285:
                quiet, ticks, _, frames = sample(proc.pid)
            if pace and i == 375:
                end, consumed, _, count = sample(proc.pid)
                rate = (count - frames) / (end - quiet)
                print(f'Quiet animation {rate:.1f} commits/s, '
                      f'{100*(consumed-ticks)/(end-quiet):.1f}% of one core')
                assert 0 < rate <= 32, 'GPU animation should settle below 32 fps'
            event('ui', 'frame')
            time.sleep(1/60)
        if term:
            proc.terminate()
        else:
            event('lifecycle', 'stop')
        assert proc.wait(timeout=6) == 0
        print(profile, "commits before suspend", before, "total", len(commits))
        if media:
            print('stream bounds', positions, 'pipe sizes', {k: list(map(len,v)) for k,v in tracks.items()})
            assert any(t[:4] == b'DKIF' and t[8:12] == (b'H264' if pi3 else b'VP90') and len(t) > 1024
                       for t in tracks.get('video_fd', []))
            assert any(t[0] == 255 and t[1] & 246 == 240
                       for t in tracks.get('audio_fd', []) if len(t) > 1024)
            assert dict(x=0, y=0, w=5000, h=5000) in positions
            assert not failed.is_set(), 'a failed call ended the video'
            # Only the local, generated fixture is written for decoder checks.
            for key, filename in [('video_fd', 'out.ivf'), ('audio_fd', 'out.aac')]:
                (Path('target/fixtures') / filename).write_bytes(max(tracks[key], key=len))
        assert reentered.is_set(), 'could not refocus the local Search control'
        assert not faults and ready.is_set() and before > 5 and len(commits) > before + 5
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
